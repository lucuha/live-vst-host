#include "Engine.h"
#include "RealtimeSwitch.h"
#include <utility>

using namespace juce;
namespace {
constexpr int slotCount = 128, maxEffects = 32;
bool valid(int slot) { return slot >= 0 && slot < slotCount; }
File folder() { return File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile("LiveVstHost"); }
File preset(int slot) { return folder().getChildFile("Presets").getChildFile("slot-" + String(slot) + ".xml"); }
File deviceFile() { return folder().getChildFile("device.xml"); }

struct Effect {
    PluginDescription desc;
    MemoryBlock state;
    bool bypass = false;
};
using Patch = std::vector<Effect>;
struct Node {
    Effect effect;
    std::unique_ptr<AudioPluginInstance> plugin;
};
struct Chain {
    std::vector<Node> nodes;
    MidiBuffer midi;
    double rate = 0;
    int block = 0;
    // Message thread holds ownership. Pending, playing and fading pointers
    // each own a pin, moved (not copied) by atomic mailbox exchanges.
    std::atomic<int> pins{0};

    ~Chain() { for (auto& n : nodes) n.plugin->releaseResources(); }
    int latency() const {
        int64 total = 0;
        for (auto& n : nodes)
            if (!n.effect.bypass) total += std::max(0, n.plugin->getLatencySamples());
        return static_cast<int>(std::min<int64>(total, 0x7fffffff));
    }
    Patch snapshot() const {
        Patch p;
        // VST3 getState is a UI-thread call. Only explicit edits and saves
        // snapshot a live processor; MIDI recall never serialises a plug-in.
        for (auto& n : nodes) {
            p.push_back({n.effect.desc, {}, n.effect.bypass});
            n.plugin->getStateInformation(p.back().state);
        }
        return p;
    }
    void render(AudioBuffer<float>& buffer, int frames) {
        auto* left = buffer.getWritePointer(0);
        auto* right = buffer.getWritePointer(1);
        float* channels[] = {left,right};
        for (auto& n : nodes) {
            if (n.effect.bypass) continue;
            auto& fx = *n.plugin;
            const int inputs = fx.getTotalNumInputChannels(), outputs = fx.getTotalNumOutputChannels();
            if (inputs < 1 || inputs > 2 || outputs < 1 || outputs > 2 || fx.isSuspended()) continue;
            if (inputs == 1) {
                for (int j=0; j<frames; ++j) left[j] = .5f * (left[j] + right[j]);
                FloatVectorOperations::clear(right,frames);
            }
            AudioBuffer<float> view(channels, std::max(inputs,outputs), frames);
            midi.clear();
            fx.processBlock(view,midi);
            if (outputs == 1) FloatVectorOperations::copy(right,left,frames);
        }
    }
};

bool configure(AudioProcessor& fx) {
    if (fx.getBusCount(true) < 1 || fx.getBusCount(false) < 1) return false;
    fx.disableNonMainBuses();
    for (int ins : {2,1}) for (int outs : {2,1}) {
        auto layout = fx.getBusesLayout();
        layout.getChannelSet(true,0) = ins == 2 ? AudioChannelSet::stereo() : AudioChannelSet::mono();
        layout.getChannelSet(false,0) = outs == 2 ? AudioChannelSet::stereo() : AudioChannelSet::mono();
        if (fx.setBusesLayout(layout) && fx.getTotalNumInputChannels()==ins
                                      && fx.getTotalNumOutputChannels()==outs) return true;
    }
    return false;
}
struct Editor final : DocumentWindow {
    explicit Editor(AudioPluginInstance& fx)
        : DocumentWindow(fx.getName(), Colours::darkgrey, DocumentWindow::closeButton) {
        setUsingNativeTitleBar(true);
        auto* content = fx.hasEditor() ? fx.createEditorAndMakeActive() : nullptr;
        if (!content) content = new GenericAudioProcessorEditor(fx);
        setResizable(content->isResizable(),false);
        setContentOwned(content,true);
        centreWithSize(getWidth(),getHeight());
        setVisible(true);
    }
    void closeButtonPressed() override { setVisible(false); }
};
void publishPeak(std::atomic<float>& peak, float value) {
    float old = peak.load(std::memory_order_relaxed);
    // The meter may reset between our read and update. In particular, even
    // when old >= value, verify old before deciding to discard this window.
    while (!peak.compare_exchange_weak(old, std::max(old,value), std::memory_order_relaxed)) {}
}
} // namespace

struct LiveEngine::Impl final : Timer, AudioIODeviceCallback, MidiInputCallback {
    AudioDeviceManager manager;
    AudioPluginFormatManager formats;
    std::vector<std::unique_ptr<Chain>> pool;
    std::array<Chain*,slotCount> slots{};
    std::array<String,slotCount> names;
    std::unique_ptr<Editor> editor;
    Chain* working = nullptr;
    int selected = -1;
    String notice;
    File testFile;
    File pathFor(int slot) const { return testFile==File() ? preset(slot) : testFile; }
    bool started = false;
    live::Mailbox<Chain> pending;
    std::atomic<int> program{-1}, guitar{0}, block{512}, ioLatency{0};
    std::atomic<double> rate{48000};
    std::atomic<bool> changed{false};
    live::OutputGate gate;
    std::atomic<float> inPeak{0}, outPeak{0};
    // Device callback only.
    Chain* current = nullptr;
    Chain* incoming = nullptr;
    AudioBuffer<float> a,b;
    live::SwitchEnvelope envelope;
    static_assert(std::atomic<Chain*>::is_always_lock_free && std::atomic<float>::is_always_lock_free);

    Impl() {
        formats.addFormat(std::make_unique<VST3PluginFormat>());
        for (int i=0; i<slotCount; ++i) {
            auto f = preset(i);
            if (f.existsAsFile() && f.getSize() <= 64*1024*1024)
                if (auto xml = parseXML(f); xml && xml->hasTagName("LIVE_PRESET"))
                    names[i] = xml->getStringAttribute("name");
        }
        String error;
        select(make({},error), -1);
    }
    ~Impl() override {
        stopTimer();
        if (started) {
            manager.removeMidiInputDeviceCallback({},this);
            manager.removeAudioCallback(this);
            if (auto xml = manager.createStateXml()) {
                folder().createDirectory();
                xml->writeTo(deviceFile());
            }
            manager.closeAudioDevice();
        }
        editor.reset();
        pool.clear();
    }
    bool fresh(const Chain* c) const {
        return c && c->rate == rate.load() && c->block == block.load();
    }
    Chain* make(Patch patch, String& error) {
        auto chain = std::make_unique<Chain>();
        chain->rate = rate.load();
        chain->block = block.load();
        chain->midi.ensureSize(4096);
        for (auto& e : patch) {
            auto p = formats.createPluginInstance(e.desc,chain->rate,chain->block,error);
            if (!p) {
                if (error.isEmpty()) error = "Cannot load " + e.desc.name;
                return nullptr;
            }
            if (!configure(*p)) { error = "Unsupported channel layout: " + e.desc.name; return nullptr; }
            p->setRateAndBufferSizeDetails(chain->rate,chain->block);
            if (e.state.getSize()) p->setStateInformation(e.state.getData(),static_cast<int>(e.state.getSize()));
            e.state.reset();
            p->prepareToPlay(chain->rate,chain->block);
            chain->nodes.push_back({std::move(e),std::move(p)});
        }
        pool.push_back(std::move(chain));
        return pool.back().get();
    }
    void select(Chain* target, int slot) {
        editor.reset();
        working = target;
        selected = slot;
        notice.clear();
        pending.publish(target);
    }
    String replace(Patch patch) {
        String error;
        if (auto* c = make(std::move(patch),error)) select(c,-1);
        return error;
    }
    void timerCallback() override {
        if (changed.exchange(false) && !fresh(working)) {
            auto slot = selected;
            auto error = replace(working->snapshot());
            if (error.isNotEmpty()) notice = error;
            else selected = slot;
        }
        const int pc = program.exchange(-1);
        if (valid(pc)) {
            if (fresh(slots[pc])) select(slots[pc],pc);
            else notice = "PC " + String(pc) + ": preload this slot first";
        }
        std::erase_if(pool,[this](const auto& c) {
            return c.get()!=working && c->pins.load()==0 &&
                   std::find(slots.begin(),slots.end(),c.get())==slots.end();
        });
    }
    void handleIncomingMidiMessage(MidiInput*,const MidiMessage& m) override {
        if (m.isProgramChange()) program.store(m.getProgramChangeNumber());
    }
    void audioDeviceAboutToStart(AudioIODevice* d) override {
        gate.stopped();
        rate.store(d->getCurrentSampleRate());
        block.store(std::max(1,d->getCurrentBufferSizeSamples()));
        ioLatency.store(std::max(0,d->getInputLatencyInSamples())+std::max(0,d->getOutputLatencyInSamples()));
        a.setSize(2,block.load());
        b.setSize(2,block.load());
        changed.store(true);
        gate.started();
    }
    void audioDeviceError(const String&) override {
        gate.stopped();
    }
    void audioDeviceStopped() override {
        gate.stopped();
        ioLatency.store(0);
        if (incoming) {
            current->pins.fetch_sub(1);
            current = std::exchange(incoming,nullptr);
        }
    }
    void audioDeviceIOCallbackWithContext(const float* const* input, int ni, float* const* output,
                                          int no, int count, const AudioIODeviceCallbackContext&) override {
        ScopedNoDenormals noDenormals;
        int channel = guitar.load();
        auto* source = channel >= 0 && channel < ni ? input[channel] : nullptr;
        float inMax = 0.f, outMax = 0.f;
        if (!live::OutputGate::isOnline(gate.snapshot()) || a.getNumSamples()==0) {
            for (int c=0; c<no; ++c) if (output[c]) FloatVectorOperations::clear(output[c],count);
            return;
        }
        for (int offset=0; offset<count;) {
            int n = std::min(count-offset,a.getNumSamples());
            if (!incoming) {
                if (auto* p = pending.take()) {
                    if (p == current || !fresh(p)) {
                        p->pins.fetch_sub(1);
                    } else if (!fresh(current)) {
                        if (current) current->pins.fetch_sub(1);
                        current = p;
                    } else {
                        incoming = p;
                        envelope.begin(incoming->latency(),rate.load());
                    }
                }
            }
            if (source) {
                auto* left = a.getWritePointer(0);
                auto* right = a.getWritePointer(1);
                for (int i=0; i<n; ++i) {
                    const float sample = live::finiteOrZero(source[offset+i]);
                    inMax = std::max(inMax,std::abs(sample));
                    left[i] = right[i] = sample;
                }
            } else a.clear();
            if (incoming) for (int c=0; c<2; ++c) b.copyFrom(c,0,a,c,0,n);
            if (fresh(current)) current->render(a,n);
            else a.clear();
            if (incoming) incoming->render(b,n);
            const bool silent = !source || !live::OutputGate::isEnabled(gate.snapshot());
            for (int i=0; i<n; ++i) {
                float gain = incoming ? envelope.next() : 0.f;
                for (int c=0; c<no; ++c) {
                    if (!output[c]) continue;
                    float v = 0.f;
                    if (!silent && c<2) {
                        v = live::finiteOrZero(a.getSample(c,i));
                        if (incoming) v = (1.f-gain)*v + gain*live::finiteOrZero(b.getSample(c,i));
                        outMax = std::max(outMax,std::abs(v));
                    }
                    output[c][offset+i] = live::safeOutput(v);
                }
            }
            if (incoming && envelope.finished()) {
                current->pins.fetch_sub(1);
                current = std::exchange(incoming,nullptr);
            }
            offset+=n;
        }
        publishPeak(inPeak,inMax);
        publishPeak(outPeak,outMax);
    }
};

LiveEngine::LiveEngine() : impl(std::make_unique<Impl>()) {}
LiveEngine::~LiveEngine() = default;
AudioDeviceManager& LiveEngine::deviceManager() { return impl->manager; }
String LiveEngine::start() {
    auto& h = *impl;
    if (h.started) return {};
    auto saved = deviceFile().existsAsFile() ? parseXML(deviceFile()) : nullptr;
    auto err = h.manager.initialise(1,2,saved.get(),true);
    h.manager.addAudioCallback(&h);
    h.manager.addMidiInputDeviceCallback({},&h);
    h.startTimerHz(100);
    h.started = true;
    return err;
}
void LiveEngine::setMuted(bool v) {
    if (v) { impl->gate.mute(); return; }
    const auto state = impl->gate.snapshot();
    if (impl->fresh(impl->working)) impl->gate.enable(state);
}
bool LiveEngine::muted() const { return !live::OutputGate::isEnabled(impl->gate.snapshot()); }
void LiveEngine::setInputChannel(int index) { impl->guitar.store(std::max(0,index)); }
int LiveEngine::inputChannel() const { return impl->guitar.load(); }
int LiveEngine::blockSize() const { return impl->block.load(); }
double LiveEngine::sampleRate() const { return live::OutputGate::isOnline(impl->gate.snapshot()) ? impl->rate.load() : 0.0; }
int LiveEngine::deviceLatency() const { return impl->ioLatency.load(); }
int LiveEngine::pluginLatency() const { return impl->working->latency(); }
float LiveEngine::inputPeak() const { return impl->inPeak.exchange(0.f); }
float LiveEngine::peak() const { return impl->outPeak.exchange(0.f); }
int LiveEngine::activeSlot() const { return impl->selected; }
String LiveEngine::status() const { return impl->notice; }
String LiveEngine::presetName(int slot) const { return valid(slot) ? impl->names[slot] : String(); }
bool LiveEngine::ready(int slot) const { return valid(slot) && impl->fresh(impl->slots[slot]); }
std::vector<LiveEngine::PluginInfo> LiveEngine::plugins() const {
    std::vector<PluginInfo> list;
    for (auto& n : impl->working->nodes)
        list.push_back({n.effect.desc.name,n.effect.bypass,n.plugin->getLatencySamples()});
    return list;
}

String LiveEngine::addPlugin(const File& f) {
    if (!f.exists() || !f.hasFileExtension("vst3")) return "Choose a .vst3 file or bundle";
    if (impl->working->nodes.size() >= maxEffects) return "32 effects maximum";
    OwnedArray<PluginDescription> types;
    impl->formats.getFormat(0)->findAllTypesForFile(types,f.getFullPathName());
    for (auto* desc : types) {
        if (desc->isInstrument || desc->numInputChannels < 1 || desc->numOutputChannels < 1) continue;
        auto patch = impl->working->snapshot();
        patch.push_back({*desc,{},false});
        return impl->replace(std::move(patch));
    }
    return "No compatible audio effect in " + f.getFileName();
}
String LiveEngine::movePlugin(int i, int delta) {
    auto patch = impl->working->snapshot();
    if (i<0 || i>=int(patch.size()) || (delta!=1 && delta!=-1) ||
        i+delta<0 || i+delta>=int(patch.size())) return "Cannot move this effect";
    std::swap(patch[size_t(i)],patch[size_t(i+delta)]);
    return impl->replace(std::move(patch));
}
String LiveEngine::removePlugin(int i) {
    auto patch = impl->working->snapshot();
    if (i<0 || i>=int(patch.size())) return "Select an effect";
    patch.erase(patch.begin()+i);
    return impl->replace(std::move(patch));
}
String LiveEngine::setBypass(int i, bool v) {
    auto patch = impl->working->snapshot();
    if (i<0 || i>=int(patch.size())) return "Select an effect";
    patch[size_t(i)].bypass = v;
    return impl->replace(std::move(patch));
}
String LiveEngine::openEditor(int i) {
    auto& h = *impl;
    if (i<0 || i>=int(h.working->nodes.size())) return "Select an effect";
    // A ready slot is a snapshot; don't let edits mutate the saved version.
    if (valid(h.selected) && h.slots[h.selected]==h.working) {
        String err;
        auto* copy = h.make(h.working->snapshot(),err);
        if (!copy) return err;
        h.slots[h.selected] = copy;
    }
    h.selected = -1;
    h.editor.reset();
    h.editor = std::make_unique<Editor>(*h.working->nodes[size_t(i)].plugin);
    return {};
}

String LiveEngine::savePreset(int slot,const String& name) {
    if (!valid(slot) || name.trim().isEmpty()) return "Choose a slot and enter a name";
    auto patch = impl->working->snapshot();
    XmlElement xml("LIVE_PRESET");
    xml.setAttribute("version",1);
    xml.setAttribute("name",name.trim());
    for (auto& e : patch) {
        auto* element = xml.createNewChildElement("effect");
        element->setAttribute("bypass",e.bypass);
        element->setAttribute("state",e.state.toBase64Encoding());
        element->addChildElement(e.desc.createXml().release());
    }
    String error;
    auto* copy = impl->make(std::move(patch),error);
    if (!copy) return error;
    auto path = impl->pathFor(slot);
    auto text = xml.toString();
    if (text.getNumBytesAsUTF8() > 64*1024*1024) return "Preset exceeds 64 MiB";
    if (path.getParentDirectory().createDirectory().failed() || !path.replaceWithText(text))
        return "Cannot write " + path.getFullPathName();
    impl->slots[slot] = copy;
    impl->names[slot] = name.trim();
    impl->selected = slot;
    return {};
}
String LiveEngine::preload(int slot) {
    if (!valid(slot)) return "Invalid slot";
    auto path = impl->pathFor(slot);
    if (!path.existsAsFile()) return "Empty preset";
    if (path.getSize() > 64*1024*1024) return "Preset exceeds 64 MiB";
    auto xml = parseXML(path);
    if (!xml || !xml->hasTagName("LIVE_PRESET") || xml->getIntAttribute("version")!=1)
        return "Invalid preset";
    Patch patch;
    for (auto* child : xml->getChildIterator()) {
        Effect e;
        auto* desc = child->getFirstChildElement();
        if (patch.size()>=maxEffects || !child->hasTagName("effect") || !desc ||
            !e.desc.loadFromXml(*desc) || e.desc.pluginFormatName!="VST3" || e.desc.isInstrument ||
            !File::isAbsolutePath(e.desc.fileOrIdentifier) ||
            !File(e.desc.fileOrIdentifier).hasFileExtension("vst3") ||
            !File(e.desc.fileOrIdentifier).exists()) return "Missing or invalid VST3 in preset";
        const auto state = child->getStringAttribute("state");
        if (state.getLargeIntValue() < 0 || state.getLargeIntValue() > state.length() ||
            !e.state.fromBase64Encoding(state) || e.state.toBase64Encoding()!=state)
            return "Corrupt plug-in state";
        e.bypass = child->getBoolAttribute("bypass");
        patch.push_back(std::move(e));
    }
    String error;
    auto* loaded = impl->make(std::move(patch),error);
    if (!loaded) return error;
    impl->slots[slot] = loaded;
    impl->names[slot] = xml->getStringAttribute("name");
    return {};
}
String LiveEngine::recall(int slot) {
    if (!ready(slot)) {
        if (auto err = preload(slot); err.isNotEmpty()) return err;
    }
    impl->select(impl->slots[slot],slot);
    return {};
}

// Exercises the real device callback without opening a driver, instantiating
// third-party plug-ins, showing an editor, or changing any saved settings.
int LiveEngine::runOfflineTest() {
    LiveEngine engine;
    auto& h = *engine.impl;
    if (!engine.muted() || engine.sampleRate()!=0.0) return 1;
    constexpr int frames = 137;
    std::array<float,frames> left{}, right{}, dry{}, other{};
    const float* input[] = {dry.data(),other.data()};
    float* output[] = {left.data(),right.data()};
    dry.fill(.25f);
    other.fill(-.75f);
    auto process = [&](float expected) {
        left.fill(9.f);
        right.fill(9.f);
        h.audioDeviceIOCallbackWithContext(input,2,output,2,frames,{});
        for (int j=0;j<frames;++j)
            if (!(std::abs(left[j]-expected)<1.e-6f && std::abs(right[j]-expected)<1.e-6f)) return false;
        return true;
    };
    engine.setMuted(false);
    if (!engine.muted() || !process(0.f)) return 2;
    h.gate.started();
    h.a.setSize(2,64);
    h.b.setSize(2,64);
    if (!process(0.f) || engine.inputPeak()!=.25f || engine.peak()!=0.f) return 3;
    engine.setMuted(false);
    if (!process(.25f) || engine.peak()!=.25f) return 4;
    engine.setInputChannel(1);
    if (!process(-.75f)) return 5;
    engine.setInputChannel(2);
    if (!process(0.f)) return 6;
    engine.setInputChannel(0);
    String error;
    h.slots[127] = h.make({},error);
    h.slots[0] = h.make({},error);
    auto pc = [&](int number) {
        h.handleIncomingMidiMessage(nullptr,MidiMessage::programChange(16,number));
        h.timerCallback();
    };
    pc(42);
    if (engine.activeSlot()!=-1 || engine.status().isEmpty()) return 7;
    pc(127);
    if (!process(.25f) || !h.incoming || engine.activeSlot()!=127) return 8;
    pc(127);
    pc(0);
    for (int j=0;j<11;++j) {
        h.timerCallback();
        if (!process(.25f)) return 9;
    }
    if (h.current!=h.slots[0] || h.incoming || h.current->pins.load()!=1 ||
        h.slots[127]->pins.load()!=0 || engine.activeSlot()!=0) return 10;
    h.timerCallback();
    if (h.pool.size()!=2 || engine.ready(-1) || engine.ready(128)) return 11;
    dry.fill(1.5f);
    if (!process(1.f) || engine.peak()!=1.5f) return 12;
    dry.fill(std::numeric_limits<float>::quiet_NaN());
    if (!process(0.f)) return 13;
    dry.fill(.25f);
    h.audioDeviceError("test");
    if (!process(0.f) || !engine.muted() || engine.sampleRate()!=0.0) return 14;
    h.audioDeviceStopped();

    // Restart at a new rate with a pending chain prepared for the old one.
    pc(127);
    h.rate.store(44100);
    h.block.store(64);
    h.gate.started();
    engine.setMuted(false);
    if (!engine.muted() || !process(0.f) || h.current == h.slots[127]) return 15;
    h.changed.store(true);
    h.timerCallback();
    engine.setMuted(false);
    if (engine.muted() || !process(.25f) || !h.fresh(h.current) || engine.ready(127)) return 16;
    h.audioDeviceStopped();
    return 0;
}

// Opt-in only: opening a VST3 executes its native code. The sandbox here is
// for preset storage only, NOT for isolating untrusted plug-ins.
int LiveEngine::runPluginTest(const File& trustedPlugin) {
    TemporaryFile temp(".xml");
    LiveEngine host;
    auto& h = *host.impl;
    h.testFile = temp.getFile();
    h.block.store(128);
    h.gate.started();
    h.a.setSize(2,128);
    h.b.setSize(2,128);
    if (host.addPlugin(trustedPlugin).isNotEmpty() || host.plugins().size()!=1) return 21;
    host.setMuted(false);
    std::array<float,128> in{}, left{}, right{};
    const float* inputs[] = {in.data()};
    float* outputs[] = {left.data(),right.data()};
    auto render = [&]() {
        float peak = 0.f;
        for (int k=0; k<375; ++k) {
            for (int j=0;j<128;++j) in[j]=.1f*std::sin(float(2.*MathConstants<double>::pi*220.*(128*k+j)/48000.));
            h.audioDeviceIOCallbackWithContext(inputs,1,outputs,2,128,{});
            for (int c=0;c<2;++c) for (int j=0;j<128;++j) {
                float sample = outputs[c][j];
                if (!std::isfinite(sample) || std::abs(sample)>1.f) return false;
                peak = std::max(peak,std::abs(sample));
            }
        }
        return peak>1.e-7f && !h.incoming && h.current==h.working;
    };
    if (!render()) return 22;
    if (host.savePreset(0,"Offline").isNotEmpty() || !host.ready(0)) return 23;
    if (host.preload(0).isNotEmpty() || host.presetName(0)!="Offline") return 24;
    if (host.removePlugin(0).isNotEmpty() || !host.plugins().empty() || !render()) return 25;
    h.handleIncomingMidiMessage(nullptr,MidiMessage::programChange(1,0));
    h.timerCallback();
    if (host.activeSlot()!=0 || host.plugins().size()!=1 || !render()) return 26;
    if (host.setBypass(0,true).isNotEmpty() || host.pluginLatency()!=0 || !render()) return 27;
    h.timerCallback();
    if (host.recall(0).isNotEmpty() || host.plugins()[0].bypassed || !render()) return 28;
    h.audioDeviceStopped();
    return 0;
}

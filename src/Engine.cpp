#include "Engine.h"
#include "PluginFile.h"
#include "RealtimeSwitch.h"
#include "MidiControls.h"
#include "DelayLine.h"
#include "FiniteSignal.h"
#include <utility>
#include <chrono>
#include <initializer_list>
#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
#endif

using namespace juce;
namespace {
constexpr int slotCount = 128, maxEffects = 32;
bool valid(int slot) { return slot >= 0 && slot < slotCount; }
File folder() { return File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile("LiveVstHost"); }
File preset(int slot) { return folder().getChildFile("Presets").getChildFile("slot-" + String(slot) + ".xml"); }
File deviceFile() { return folder().getChildFile("device.xml"); }

File recoveryFile() { return folder().getChildFile("recovery.xml"); }

struct Route {
    String driver, device, input, output;
    BigInteger inputs, outputs;
    double rate;
    int block;
    bool known() const {
        return driver.isNotEmpty() && device.isNotEmpty() && input.isNotEmpty() && output.isNotEmpty()
            && !inputs.isZero() && !outputs.isZero() && rate>0 && block>0;
    }
    bool operator==(const Route&) const = default;
};

constexpr size_t maxMidiBindings = 64;
struct MidiBinding {
    String id;
    int key;
    float savedValue;
};
HostedAudioProcessorParameter* hosted(AudioPluginInstance& plugin, const String& id) {
    for (auto* parameter : plugin.getParameters())
        if (auto* p = dynamic_cast<HostedAudioProcessorParameter*>(parameter);
            p && p->isAutomatable() && p->getParameterID()==id)
            return p;
    return nullptr;
}
float midiValue(const AudioProcessorParameter& p, int value) {
    const auto normal = float(value)/127.f;
    const int intervals = p.isDiscrete() ? p.getNumSteps()-1 : 0;
    return intervals>0 ? std::round(normal*intervals)/intervals : normal;
}
bool decimal(const String& value, int low, int high) {
    const int n = value.getIntValue();
    return n>=low && n<=high && value==String(n);
}

struct Effect {
    PluginDescription desc;
    MemoryBlock state;
    bool bypass = false;
    std::vector<MidiBinding> bindings;
    int source = LiveEngine::previousEffect;
    LiveEngine::RouteMode mode = LiveEngine::RouteMode::stereo;
    int returnLevel = 0; // Tenths of a dB, applied only to parallel returns.
    int inputGain = 0, outputGain = 0;
    bool simpleEditor = false;
};
using Patch = std::vector<Effect>;
int routeSource(int index,int source) { return source==LiveEngine::previousEffect ? index-1 : source; }
void eraseEffect(Patch& patch,int index) {
    const int upstream = routeSource(index,patch[size_t(index)].source);
    patch.erase(patch.begin()+index);
    for (int j=0;j<int(patch.size());++j) {
        auto& source = patch[size_t(j)].source;
        if (source==index || (j==index && source==LiveEngine::previousEffect && upstream!=j-1))
            source = upstream;
        else if (source>index) --source;
    }
}
struct Node {
    Effect effect;
    std::unique_ptr<AudioPluginInstance> plugin;
};
void publishPeak(std::atomic<float>& peak, float value) {
    float old = peak.load(std::memory_order_relaxed);
    // The meter may reset between our read and update. In particular, even
    // when old >= value, verify old before deciding to discard this window.
    while (!peak.compare_exchange_weak(old, std::max(old,value), std::memory_order_relaxed)) {}
}
float signalPeak(const AudioBuffer<float>& buffer, int first, int channels, int frames) {
    float peak = 0.f;
    for (int c=first;c<first+channels;++c)
        peak = std::max(peak,buffer.getMagnitude(c,0,frames));
    return peak;
}
bool finiteSignal(const AudioBuffer<float>& buffer,int first,int channels,int frames) {
    for (int c=first;c<first+channels;++c) {
        const auto* samples = buffer.getReadPointer(c);
        if (!live::allFinite(samples,frames)) return false;
    }
    return true;
}
struct FxGain {
    std::atomic<float> target{1.f};
    SmoothedValue<float> ramp;
    static float linear(int db10) { return Decibels::decibelsToGain(float(db10)*.1f); }
    void init(double rate,int db10) {
        const auto g = linear(db10);
        target.store(g,std::memory_order_relaxed);
        ramp.reset(rate,.005);
        ramp.setCurrentAndTargetValue(g);
    }
    void apply(AudioBuffer<float>& buffer,int first,int channels,int frames) {
        ramp.setTargetValue(target.load(std::memory_order_relaxed));
        if (!ramp.isSmoothing()) {
            const auto g = ramp.getCurrentValue();
            if (g!=1.f) for (int c=first;c<first+channels;++c) buffer.applyGain(c,0,frames,g);
            return;
        }
        auto* left = buffer.getWritePointer(first);
        auto* right = channels==2 ? buffer.getWritePointer(first+1) : nullptr;
        for (int i=0;i<frames;++i) {
            const auto g = ramp.getNextValue();
            left[i]*=g;
            if (right) right[i]*=g;
        }
    }
};
struct EffectGains { FxGain in, out; };
struct Chain {
    std::uint64_t id = 0;
    std::vector<Node> nodes;
    MidiBuffer midi;
    std::vector<AudioBuffer<float>> stages;
    AudioBuffer<float> single;
    std::vector<int> ends;
    bool parallel = false, compensate = false;
    struct MeterPeaks { std::atomic<float> in{}, out{}; };
    std::array<MeterPeaks,maxEffects> meters;
    std::array<EffectGains,maxEffects> gains;
    std::array<std::atomic<float>,maxEffects> returnTarget{};
    std::array<SmoothedValue<float>,maxEffects> returnGain;
    static_assert(std::atomic<float>::is_always_lock_free);
    static float levelGain(int tenthsDb) {
        return Decibels::decibelsToGain(float(tenthsDb)*.1f);
    }
    void initReturn(int index, int level) {
        const auto i = size_t(index);
        const auto g = levelGain(level);
        returnTarget[i].store(g,std::memory_order_relaxed);
        returnGain[i].reset(rate, .005);
        returnGain[i].setCurrentAndTargetValue(g);
    }
    void mixReturns(AudioBuffer<float>& buffer,int frames) {
        // Keep the existing average at 0 dB, and don't turn other routes up
        // when one return is turned down.
        const auto scale = 1.f/float(ends.size());
        for (int c=0;c<2;++c) buffer.clear(c,0,frames);
        for (int i : ends) {
            auto& ramp = returnGain[size_t(i)];
            ramp.setTargetValue(returnTarget[size_t(i)].load(std::memory_order_relaxed));
            const auto& stage = stages[size_t(i)];
            if (!ramp.isSmoothing()) {
                for (int c=0;c<2;++c) buffer.addFrom(c,0,stage,c,0,frames,ramp.getCurrentValue()*scale);
                continue;
            }
            auto* left = buffer.getWritePointer(0);
            auto* right = buffer.getWritePointer(1);
            const auto* inLeft = stage.getReadPointer(0);
            const auto* inRight = stage.getReadPointer(1);
            for (int j=0;j<frames;++j) {
                const auto gain = ramp.getNextValue()*scale;
                left[j] += inLeft[j]*gain;
                right[j] += inRight[j]*gain;
            }
        }
    }
    std::array<int,maxEffects> preparedLatency{};
    std::array<live::DelayLine,maxEffects> drySide;
    std::array<std::array<live::DelayLine,2>,maxEffects> returns;
    std::atomic<bool> compensationStale{false};
    size_t delayFloats = 0;
    std::atomic<int> cachedLatency{0};
    static constexpr size_t maxPerChain = 256*1024, maxPool = 4*1024*1024;

    static int declared(const Node& n) {
        return n.effect.bypass ? 0 : std::max(0,n.plugin->getLatencySamples());
    }
    bool prepareCompensation(size_t available) {
        if (!compensate || ends.size()<2) return true;
        std::array<int64,maxEffects> path{};
        int64 longest = 0, count = 0;
        using M = LiveEngine::RouteMode;
        for (int i=0;i<int(nodes.size());++i) {
            const auto index = size_t(i);
            const auto& node = nodes[index];
            const int source = routeSource(i,node.effect.source);
            preparedLatency[index] = declared(node);
            path[index] = (source>=0 ? path[size_t(source)] : 0) + preparedLatency[index];
            longest = std::max(longest,path[index]);
            if (node.effect.mode==M::left || node.effect.mode==M::right) count += preparedLatency[index];
        }
        for (auto i : ends) count += 2*(longest-path[size_t(i)]);
        if (count>int64(std::min(available,maxPerChain))) return false;
        delayFloats = size_t(count);
        for (size_t i=0;i<nodes.size();++i)
            if (nodes[i].effect.mode==M::left || nodes[i].effect.mode==M::right)
                drySide[i].prepare(preparedLatency[i]);
        for (auto i : ends)
            for (auto& line : returns[size_t(i)]) line.prepare(int(longest-path[size_t(i)]));
        return true;
    }
    double rate = 0;
    int block = 0;
    // Message thread holds ownership. Pending, playing and fading pointers
    // each own a pin, moved (not copied) by atomic mailbox exchanges.
    std::atomic<int> pins{0};

    ~Chain() { for (auto& n : nodes) n.plugin->releaseResources(); }
    int latency() const {
        std::array<int64,maxEffects> path{};
        int64 total = 0;
        for (int i=0; i<int(nodes.size()); ++i) {
            const auto& n = nodes[size_t(i)];
            const int source = routeSource(i,n.effect.source);
            path[size_t(i)] = (source>=0 ? path[size_t(source)] : 0)
                + (n.effect.bypass ? 0 : std::max(0,n.plugin->getLatencySamples()));
            total = std::max(total,path[size_t(i)]);
        }
        return static_cast<int>(std::min<int64>(total, 0x7fffffff));
    }
    void pollDeclaredLatency() {
        cachedLatency.store(latency(),std::memory_order_relaxed);
        if (!compensate || ends.size()<2 || compensationStale.load(std::memory_order_relaxed)) return;
        for (size_t i=0;i<nodes.size();++i) if (declared(nodes[i])!=preparedLatency[i]) {
            compensationStale.store(true,std::memory_order_relaxed);
            break;
        }
    }
    Patch snapshot() const {
        Patch p;
        // VST3 getState is a UI-thread call. Only explicit edits and saves
        // snapshot a live processor; MIDI recall never serialises a plug-in.
        for (auto& n : nodes) {
            p.push_back({n.effect.desc, {}, n.effect.bypass, n.effect.bindings, n.effect.source, n.effect.mode, n.effect.returnLevel, n.effect.inputGain, n.effect.outputGain, n.effect.simpleEditor});
            for (auto& binding : p.back().bindings)
                if (auto* param = hosted(*n.plugin,binding.id))
                    binding.savedValue = jlimit(0.f,1.f,live::finiteOrZero(param->getValue()));
            n.plugin->getStateInformation(p.back().state);
        }
        return p;
    }
    void restoreMappedValues() {
        for (auto& node : nodes)
            for (auto& binding : node.effect.bindings)
                if (auto* param = hosted(*node.plugin,binding.id); param && param->getValue()!=binding.savedValue)
                    param->setValueNotifyingHost(binding.savedValue);
    }
    void prepareRouting() {
        std::array<bool,maxEffects> feeds{};
        bool needsMono = false;
        for (int i=0; i<int(nodes.size()); ++i) {
            const auto& effect = nodes[size_t(i)].effect;
            gains[size_t(i)].in.init(rate,effect.inputGain);
            gains[size_t(i)].out.init(rate,effect.outputGain);
            const int source = routeSource(i,effect.source);
            if (source>=0) feeds[size_t(source)] = true;
            parallel |= source!=i-1;
            needsMono |= effect.mode==LiveEngine::RouteMode::left || effect.mode==LiveEngine::RouteMode::right;
        }
        if (needsMono) single.setSize(2,block);
        if (!parallel) return;
        stages.resize(nodes.size());
        for (int i=0; i<int(nodes.size()); ++i) {
            stages[size_t(i)].setSize(2,block);
            if (!feeds[size_t(i)]) {
                ends.push_back(i);
                initReturn(i,nodes[size_t(i)].effect.returnLevel);
            }
        }
    }
    bool renderNode(Node& n,AudioBuffer<float>& buffer,int frames,MeterPeaks* meter,bool validateOutput = false,EffectGains* trim = nullptr) {
        using M = LiveEngine::RouteMode;
        const auto mode = n.effect.mode;
        const int side = mode==M::left ? 0 : mode==M::right ? 1 : -1;
        if (n.effect.bypass) {
            if (meter) {
                const auto peak = signalPeak(buffer,std::max(0,side),side<0 ? 2 : 1,frames);
                publishPeak(meter->in,peak);
                publishPeak(meter->out,peak);
            }
            return true;
        }
        auto& fx = *n.plugin;
        const int inputs = fx.getTotalNumInputChannels(), outputs = fx.getTotalNumOutputChannels();
        if (inputs<1 || inputs>2 || outputs<1 || outputs>2 || fx.isSuspended()) return false;
        auto& work = side>=0 ? single : buffer;
        if (side>=0)
            for (int c=0;c<2;++c) work.copyFrom(c,0,buffer,side,0,frames);
        if (mode==M::swap)
            for (int j=0;j<frames;++j) std::swap(work.getWritePointer(0)[j],work.getWritePointer(1)[j]);
        float* left = work.getWritePointer(0);
        float* right = work.getWritePointer(1);
        if (inputs==1) {
            for (int j=0;j<frames;++j) left[j] = .5f*(left[j]+right[j]);
            FloatVectorOperations::clear(right,frames);
        }
        float* channels[]{left,right};
        AudioBuffer<float> view(channels,std::max(inputs,outputs),frames);
        if (trim) trim->in.apply(view,0,inputs,frames);
        if (meter) publishPeak(meter->in,signalPeak(view,0,inputs,frames));
        midi.clear();
        fx.processBlock(view,midi);
        const int outFirst = side==1 && outputs==2 ? 1 : 0;
        const int outCount = side<0 ? outputs : 1;
        if (trim) trim->out.apply(view,outFirst,outCount,frames);
        if (validateOutput && !finiteSignal(view,outFirst,outCount,frames)) return false;
        if (meter) publishPeak(meter->out,signalPeak(view,outFirst,outCount,frames));
        if (outputs==1) FloatVectorOperations::copy(right,left,frames);
        if (side>=0) buffer.copyFrom(side,0,work,side,0,frames);
        return true;
    }
    bool render(AudioBuffer<float>& buffer,int frames,bool collectMeters = false,bool validateOutput = false) {
        bool ready = true;
        if (!parallel) {
            for (size_t i=0;i<nodes.size();++i) {
                ready = renderNode(nodes[i],buffer,frames,collectMeters ? &meters[i] : nullptr,validateOutput,&gains[i]) && ready;
                if (validateOutput && !ready) return false;
            }
            return ready;
        }
        const bool align = compensate && ends.size()>1 && !compensationStale.load(std::memory_order_relaxed);
        for (int i=0;i<int(nodes.size());++i) {
            auto& node = nodes[size_t(i)];
            const int input = routeSource(i,node.effect.source);
            const auto& source = input<0 ? buffer : stages[size_t(input)];
            auto& out = stages[size_t(i)];
            for (int c=0;c<2;++c) out.copyFrom(c,0,source,c,0,frames);
            ready = renderNode(node,out,frames,collectMeters ? &meters[size_t(i)] : nullptr,validateOutput,&gains[size_t(i)]) && ready;
            if (validateOutput && !ready) return false;
            if (align) {
                using M = LiveEngine::RouteMode;
                if (node.effect.mode==M::left || node.effect.mode==M::right)
                    drySide[size_t(i)].process(out.getWritePointer(node.effect.mode==M::left ? 1 : 0),frames);
            }
        }
        if (ends.size()==1) {
            for (int c=0;c<2;++c) buffer.copyFrom(c,0,stages[size_t(ends.front())],c,0,frames);
        } else {
            if (align) for (int i : ends) for (int c=0;c<2;++c)
                returns[size_t(i)][size_t(c)].process(stages[size_t(i)].getWritePointer(c),frames);
            mixReturns(buffer,frames);
        }
        return ready && (!validateOutput || finiteSignal(buffer,0,2,frames));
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
class EditorPanel final : public Component, private ComponentListener {
public:
    EditorPanel(AudioPluginInstance& fx,bool& preferSimple,std::function<void()> mute)
        : plugin(fx), simplePreference(preferSimple), emergencyMute(std::move(mute)) {
        addAndMakeVisible(button);
        addAndMakeVisible(modeButton);
        button.onClick = emergencyMute;
        modeButton.setTitle("Switch between plug-in UI and parameter list");
        modeButton.onClick = [this] { switchMode(!simple); };
        switchMode(simplePreference);
    }
    ~EditorPanel() override { if (content) content->removeComponentListener(this); }
    void switchMode(bool useSimple) {
        if (content && simple==useSimple) return;
        if (content) {
            if (!simple && content->getWidth()>10 && content->getHeight()>10)
                nativeSize = content->getLocalBounds();
            content->removeComponentListener(this);
        }
        content.reset(); // Close the native VST view before creating another editor.
        if (!useSimple && plugin.hasEditor()) content.reset(plugin.createEditorAndMakeActive());
        simple = !content;
        if (simple) content = std::make_unique<GenericAudioProcessorEditor>(plugin);
        simplePreference = simple;
        modeButton.setButtonText(simple ? "Use plug-in UI" : "Use parameter list");
        modeButton.setEnabled(plugin.hasEditor());
        // Snapshot the requested editor dimensions before any native-peer
        // recreation. Changing window styles can synchronously resize children.
        const bool cached = !simple && !nativeSize.isEmpty() && content->isResizable();
        const bool placeholder = !simple && content->getWidth()<=10 && content->getHeight()<=10;
        const int wantedW = std::max(285,cached ? nativeSize.getWidth() : content->getWidth());
        const int wantedH = (cached ? nativeSize.getHeight() : content->getHeight())+34;
        auto* parentWindow = findParentComponentOfClass<DocumentWindow>();
        // A newly created VST3 wrapper can advertise only 10x10 until it
        // attaches. On the first generic-to-native switch rebuild the peer
        // exactly like first opening, rather than forcing this placeholder.
        const bool recreatePeer = parentWindow && placeholder && !cached && parentWindow->isOnDesktop();
        if (recreatePeer) parentWindow->removeFromDesktop();
        if (auto* window = parentWindow) {
            const bool flexible = content->isResizable();
            if (window->isFullScreen()) window->setFullScreen(false);
            // Old bounds constraints belong to the previous mode.
            window->setResizeLimits(1,1,16384,16384);
            window->setTitleBarButtonsRequired(DocumentWindow::closeButton |
                (flexible ? DocumentWindow::maximiseButton : 0),false);
            window->setResizable(flexible,false);
            window->setContentComponentSize(wantedW,wantedH);
        }
        setSize(wantedW,wantedH);
        addAndMakeVisible(*content);
        content->addComponentListener(this);
        if (recreatePeer) {
            // The title and resize flags changed while peerless.
            parentWindow->setContentComponentSize(wantedW,wantedH);
            parentWindow->addToDesktop(parentWindow->getDesktopWindowStyleFlags());
        }
        updateWindowLimits();
        // The initial attach may trigger host/plug-in size negotiations.
        // Restore the original requested client size, not the transient
        // negotiation's clamped minimum.
        if (cached || !placeholder) {
            if (auto* window = findParentComponentOfClass<DocumentWindow>())
                window->setContentComponentSize(wantedW,wantedH);
            setSize(wantedW,wantedH);
        } else {
            fitContent();
        }
        resized();
    }
    bool showsSimple() const { return simple; }
    bool canResize() const { return content->isResizable(); }
    void updateWindowLimits() {
        if (auto* window = findParentComponentOfClass<DocumentWindow>()) {
            auto minimum = juce::Rectangle<int>(0,0,1,1);
            if (auto* constraints = content->getConstrainer())
                constraints->checkBounds(minimum,content->getLocalBounds(),
                    juce::Rectangle<int>(0,0,16384,16384),false,false,true,true);
            const auto border = window->getContentComponentBorder();
            // Desktop JUCE constraints apply to the frame-inclusive rectangle,
            // whereas Component::getBounds() reports the client rectangle.
            auto frame = BorderSize<int>{};
            if (auto* peer = window->getPeer())
                if (const auto size = peer->getFrameSizeIfPresent()) frame = *size;
            const int minW = std::max(285,minimum.getWidth()) + std::max(0,border.getLeftAndRight()) + frame.getLeftAndRight();
            const int minH = std::max(90,minimum.getHeight()+34) + std::max(0,border.getTopAndBottom()) + frame.getTopAndBottom();
            window->setResizeLimits(minW,minH,std::max(16384,minW),std::max(16384,minH));
        }
    }
    void resized() override {
        const ScopedValueSetter<bool> guard(layingOut,true);
        auto area = getLocalBounds();
        auto toolbar = area.removeFromTop(34);
        button.setBounds(toolbar.removeFromLeft(toolbar.getWidth()/2).reduced(3));
        modeButton.setBounds(toolbar.reduced(3));
        if (content && content->getParentComponent()==this) {
            if (simple || content->isResizable()) {
                // VST3 constrainers may replace the whole rectangle with
                // plug-in-local coordinates. Keep the host toolbar clear.
                content->setBoundsConstrained(area);
            }
            content->setTopLeftPosition(area.getX(),area.getY());
        }
    }
    bool keyPressed(const KeyPress& key) override {
        if (key!=KeyPress(KeyPress::escapeKey)) return false;
        emergencyMute();
        return true;
    }
private:
    void fitContent() {
        setSize(std::max(285,content->getWidth()),content->getHeight()+34);
    }
    void componentMovedOrResized(Component&, bool, bool sized) override {
        if (sized && !layingOut) fitContent();
    }
    AudioPluginInstance& plugin;
    bool& simplePreference;
    juce::Rectangle<int> nativeSize;
    bool layingOut = false, simple = false;
    std::unique_ptr<AudioProcessorEditor> content;
    std::function<void()> emergencyMute;
    TextButton button{"Emergency mute"}, modeButton;
};
struct Editor final : DocumentWindow {
    explicit Editor(AudioPluginInstance& fx,bool& simple,int row,std::function<void()> mute)
        : DocumentWindow(String(row+1) + "  " + fx.getName(), Colours::darkgrey, DocumentWindow::closeButton,false), plugin(&fx) {
        setUsingNativeTitleBar(true);
        auto* panel = new EditorPanel(fx,simple,std::move(mute));
        const bool flexible = panel->canResize();
        setTitleBarButtonsRequired(DocumentWindow::closeButton |
            (flexible ? DocumentWindow::maximiseButton : 0),false);
        setResizable(flexible,false);
        setContentOwned(panel,true);
        centreWithSize(getWidth(),getHeight());
        // Attach only after a valid initial client area and window style exist.
        addToDesktop(getDesktopWindowStyleFlags());
        panel->updateWindowLimits();
        setVisible(true);
        panel->updateWindowLimits();
    }
    void closeButtonPressed() override { setVisible(false); }
    AudioPluginInstance* const plugin;
};

} // namespace

struct LiveEngine::Impl final : Timer, AudioIODeviceCallback, MidiInputCallback, AudioProcessorListener {
    AudioDeviceManager manager;
    AudioPluginFormatManager formats;
    std::vector<std::unique_ptr<Chain>> pool;
    std::array<Chain*,slotCount> slots{};
    std::array<String,slotCount> names;
    std::vector<std::unique_ptr<Editor>> editors;
    Editor* findEditor(const AudioPluginInstance* plugin) const {
        const auto it = std::find_if(editors.begin(),editors.end(),
            [plugin](const auto& editor) { return editor->plugin==plugin; });
        return it==editors.end() ? nullptr : it->get();
    }
    Chain* working = nullptr;
    std::atomic<bool> effectMeters{false};
    int selected = -1;
    std::uint64_t chainSerial = 0, nextChainId = 0;
    std::atomic<bool> activeRenderFailed{false};
    std::atomic<std::uint64_t> renderedChain{0}, rejectedChain{0};
    String notice;
    File testFile;
    File pathFor(int slot) const { return testFile==File() ? preset(slot) : testFile; }
    bool started = false;
    live::Mailbox<Chain> pending;
    live::MidiControls controls;
    AudioPluginInstance* listened = nullptr;
    std::atomic<int> touched{-1};
    int learnEffect = -1;
    String learnParameter;
    double learnUntil = 0;
    std::atomic<int> guitar{0}, block{512}, ioLatency{0};
    std::atomic<double> rate{48000};
    std::atomic<bool> changed{false};
    live::OutputGate gate;
    std::atomic<bool> autoResume{false};
    std::atomic<float> inPeak{0}, outPeak{0};
    // Device callback only. The manager serialises start/stop/error and I/O.
    Route route{};
    std::uint32_t recoveryToken{};
    int savedInput{}, inputCount{}, outputCount{};
    Chain* current = nullptr;
    Chain* incoming = nullptr;
    AudioBuffer<float> a,b;
    live::SwitchEnvelope envelope;
    static_assert(std::atomic<Chain*>::is_always_lock_free && std::atomic<float>::is_always_lock_free);

    Impl() {
        formats.addFormat(std::make_unique<VST3PluginFormat>());
       #if JUCE_WINDOWS
        formats.addFormat(std::make_unique<VSTPluginFormat>());
       #endif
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
        stopLearn();
        editors.clear();
        pool.clear();
    }
    bool fresh(const Chain* c) const {
        return c && c->rate == rate.load() && c->block == block.load();
    }
    Chain* make(Patch patch, String& error, bool compensate = false) {
        auto chain = std::make_unique<Chain>();
        chain->id = ++nextChainId;
        chain->rate = rate.load();
        chain->block = block.load();
        chain->midi.ensureSize(4096);
        for (auto& e : patch) {
            if (e.desc.pluginFormatName=="VST") {
                error=hostfile::checkLegacyDll(File(e.desc.fileOrIdentifier));
                if (error.isNotEmpty()) return nullptr;
            }
            auto p = formats.createPluginInstance(e.desc,chain->rate,chain->block,error);
            if (!p) {
                if (error.isEmpty()) error = "Cannot load " + e.desc.name;
                return nullptr;
            }
            if (e.desc.pluginFormatName=="VST") {
                // A preset describes the old plug-in. Check the loaded instance before
                // giving it that preset's native state, including after a same-path update.
                const auto actual=p->getPluginDescription();
                if (actual.isInstrument) {
                    error="VST2 instruments are not supported: " + e.desc.name;
                    return nullptr;
                }
                const auto savedId=e.desc.uniqueId!=0 ? e.desc.uniqueId : e.desc.deprecatedUid;
                if (actual.uniqueId!=savedId) {
                    error="VST2 plug-in ID changed: " + e.desc.name + ". Remove and re-add the effect.";
                    return nullptr;
                }
            }
            if (!configure(*p)) { error = "Unsupported channel layout: " + e.desc.name; return nullptr; }
            p->setRateAndBufferSizeDetails(chain->rate,chain->block);
            if (e.state.getSize()) p->setStateInformation(e.state.getData(),static_cast<int>(e.state.getSize()));
            e.state.reset();
            p->prepareToPlay(chain->rate,chain->block);
            chain->nodes.push_back({std::move(e),std::move(p)});
        }
        chain->prepareRouting();
        chain->compensate = compensate;
        chain->restoreMappedValues();
        size_t used = 0;
        for (const auto& old : pool) used += old->delayFloats;
        if (!chain->prepareCompensation(Chain::maxPool-std::min(used,Chain::maxPool))) {
            error = "Delay compensation buffer limit. Disable PDC or restart with fewer preloaded presets.";
            return nullptr;
        }
        chain->pollDeclaredLatency();
        pool.push_back(std::move(chain));
        return pool.back().get();
    }
    void select(Chain* target, int slot, bool fromMidi = false) {
        gate.cancelRecovery();
        stopLearn(!fromMidi);
        // Editors are tied to the exact processor, never a rack index.
        if (working!=target) editors.clear();
        if (valid(slot)) target->restoreMappedValues();
        target->pollDeclaredLatency();
        working = target;
        ++chainSerial;
        selected = slot;
        notice.clear();
        pending.publish(target);
    }
    String replace(Patch patch) {
        String error;
        if (auto* c = make(std::move(patch),error,working->compensate)) select(c,-1);
        return error;
    }
    void stopListening() {
        if (listened) {
            listened->removeListener(this);
            listened = nullptr;
        }
    }
    void stopLearn(bool discardMidi = true) {
        stopListening();
        if (discardMidi) controls.stop();
        touched.store(-1);
        learnEffect = -1;
        learnParameter.clear();
    }
    void audioProcessorParameterChanged(AudioProcessor*,int,float) override {}
    void audioProcessorChanged(AudioProcessor*,const ChangeDetails&) override {}
    void audioProcessorParameterChangeGestureBegin(AudioProcessor*,int index) override {
        touched.store(index);
    }
    void pollMidiControls() {
        if (learnEffect>=0) {
            if (Time::getMillisecondCounterHiRes()>=learnUntil) {
                stopLearn();
                notice = "MIDI Learn timed out";
                return;
            }
            auto& node = working->nodes[size_t(learnEffect)];
            const int touchedIndex = touched.exchange(-1);
            if (listened) {
                const auto* editor = findEditor(listened);
                if (!editor || !editor->isVisible()) {
                    stopLearn();
                    notice = "MIDI Learn cancelled: plug-in editor closed";
                    return;
                }
                if (isPositiveAndBelow(touchedIndex,node.plugin->getParameters().size())) {
                    if (auto* param = dynamic_cast<HostedAudioProcessorParameter*>(node.plugin->getParameters()[touchedIndex]);
                        param && param->isAutomatable() && param->getParameterID().isNotEmpty()) {
                        learnParameter = param->getParameterID();
                        stopListening();
                        controls.waitForCc();
                        notice = "Move MIDI pedal for " + param->getName(48);
                    }
                }
                return;
            }
            if (const int key = controls.learnedKey(); key>=0) {
                auto* param = hosted(*node.plugin,learnParameter);
                auto& bindings = node.effect.bindings;
                if (!param) notice = "MIDI target is no longer available";
                else {
                    auto existing = std::find_if(bindings.begin(),bindings.end(),
                        [this](const auto& b) { return b.id==learnParameter; });
                    const MidiBinding mapping{learnParameter,key,param->getValue()};
                    if (existing!=bindings.end()) bindings.erase(existing);
                    else if (bindings.size()>=maxMidiBindings) { stopLearn(); notice = "Too many MIDI assignments for this effect"; return; }
                    bindings.push_back(mapping);
                    notice = "Learned CH " + String(live::MidiControls::channel(key))
                        + " CC " + String(live::MidiControls::controller(key))
                        + " -> " + param->getName(48) + ". Save preset to keep it.";
                }
                // The learning event binds only; it doesn't move the parameter.
                stopLearn();
            }
            return;
        }
        std::array<int,live::MidiControls::keyCount> values;
        bool initialized = false;
        for (auto& node : working->nodes) for (auto& binding : node.effect.bindings) {
            if (!initialized) { values.fill(-2); initialized = true; }
            auto& value = values[size_t(binding.key)];
            if (value==-2) value = controls.take(binding.key);
            if (value<0) continue;
            if (auto* param = hosted(*node.plugin,binding.id)) {
                const float normal = midiValue(*param,value);
                if (param->getValue()!=normal) param->setValueNotifyingHost(normal);
            }
        }
    }
    void applySwitchFailure() {
        const auto rejected = rejectedChain.exchange(0);
        if (!rejected || working->id!=rejected) return; // A newer request already took over the UI.
        const auto audible = renderedChain.load();
        const auto it = std::find_if(pool.begin(),pool.end(),[audible](const auto& c) { return c->id==audible; });
        if (it!=pool.end()) {
            editors.clear();
            stopLearn();
            working = it->get();
            ++chainSerial;
            const auto slot = std::find(slots.begin(),slots.end(),working);
            selected = slot==slots.end() ? -1 : int(slot-slots.begin());
        }
        notice = "Switch cancelled: target VST did not render correctly. Previous sound retained.";
    }
    void timerCallback() override {
        applySwitchFailure();
        if (changed.exchange(false) && !fresh(working)) {
            auto slot = selected;
            auto error = replace(working->snapshot());
            if (error.isNotEmpty()) notice = error;
            else selected = slot;
        }
        const int pc = controls.takeProgram();
        if (valid(pc)) {
            if (fresh(slots[pc])) select(slots[pc],pc,true);
            else {
                stopLearn(false);
                controls.discardFailedProgramControls(); // CC tied to a failed recall must not touch the old patch.
                notice = "PC " + String(pc) + ": preload this slot first";
            }
        }
        pollMidiControls();
        for (auto& chain : pool)
            if (chain.get()==working || chain->pins.load()!=0) chain->pollDeclaredLatency();
        std::erase_if(pool,[this](const auto& c) {
            return c.get()!=working && c->pins.load()==0 &&
                   std::find(slots.begin(),slots.end(),c.get())==slots.end();
        });
    }
    void handleIncomingMidiMessage(MidiInput*,const MidiMessage& m) override {
        if (m.isProgramChange()) controls.receiveProgram(m.getProgramChangeNumber());
        else if (m.isController()) controls.receive(m.getChannel(),m.getControllerNumber(),m.getControllerValue());
    }
    void interruptDevice() {
        const auto change = gate.stopped();
        // Keep the original entitlement through repeated error/stop notifications.
        if (live::OutputGate::isEnabled(change.before) && autoResume.load() && current) {
            savedInput = guitar.load();
            recoveryToken = change.after;
        } else if (recoveryToken && recoveryToken == change.before) {
            recoveryToken = change.after;
        } else recoveryToken = 0;
    }
    void beginRoute(Route next, int latency) {
        activeRenderFailed.store(false,std::memory_order_relaxed);
        const auto stop = gate.stopped();
        const bool eligible = recoveryToken && recoveryToken == stop.before
                           && next.known() && route == next;
        route = std::move(next);
        inputCount = route.inputs.countNumberOfSetBits();
        outputCount = route.outputs.countNumberOfSetBits();
        rate.store(route.rate);
        block.store(std::max(1,route.block));
        ioLatency.store(latency);
        a.setSize(2,block.load());
        b.setSize(2,block.load());
        changed.store(true);
        const auto start = gate.started();
        recoveryToken = eligible && start.before == stop.after ? start.after : 0;
    }
    void audioDeviceAboutToStart(AudioIODevice* d) override {
        const auto setup = manager.getAudioDeviceSetup();
        beginRoute({d->getTypeName(), d->getName(), setup.inputDeviceName, setup.outputDeviceName,
                    d->getActiveInputChannels(), d->getActiveOutputChannels(),
                    d->getCurrentSampleRate(), d->getCurrentBufferSizeSamples()},
                   std::max(0,d->getInputLatencyInSamples()) + std::max(0,d->getOutputLatencyInSamples()));
    }
    void audioDeviceError(const String&) override {
        interruptDevice();
    }
    void audioDeviceStopped() override {
        interruptDevice();
        ioLatency.store(0);
        activeRenderFailed.store(false,std::memory_order_relaxed);
        renderedChain.store(0);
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
                        envelope.begin(incoming->cachedLatency.load(std::memory_order_relaxed),rate.load());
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
            const bool prepared = fresh(current);
            const bool metering = effectMeters.load(std::memory_order_relaxed);
            // A failed in-place render can still contain dry input or partial audio.
            const auto renderChecked = [n](auto& chain, auto& buffer, bool collect) noexcept {
                try { return chain.render(buffer,n,collect,true); }
                catch (...) { return false; }
            };
            const bool rendered = prepared && renderChecked(*current,a,metering && !incoming);
            if (!rendered) a.clear();
            if (incoming) {
                if (!renderChecked(*incoming,b,metering)) {
                    const auto rejected = incoming->id;
                    incoming->pins.fetch_sub(1);
                    incoming = nullptr;
                    renderedChain.store(current->id);
                    rejectedChain.store(rejected);
                }
            }
            // A stale token cannot undo an Esc/mute between checking and enabling.
            if (recoveryToken) {
                if (!autoResume.load() || gate.snapshot() != recoveryToken) {
                    recoveryToken = 0;
                } else if (rendered && !incoming && source && channel == savedInput
                           && ni == inputCount && no == outputCount && no > 0
                           && std::all_of(output, output + no, [](const float* buffer) { return buffer != nullptr; })) {
                    const auto token = std::exchange(recoveryToken, 0u);
                    gate.enable(token);
                }
            }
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
            const bool switched = incoming && envelope.finished();
            if (switched) {
                current->pins.fetch_sub(1);
                current = std::exchange(incoming,nullptr);
            }
            activeRenderFailed.store(!switched && prepared && !rendered,std::memory_order_relaxed);
            renderedChain.store(fresh(current) ? current->id : 0, std::memory_order_relaxed);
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
    if (auto xml = parseXML(recoveryFile()); xml && xml->hasTagName("RECOVERY"))
        h.autoResume.store(xml->getStringAttribute("enabled") == "1");
    auto saved = deviceFile().existsAsFile() ? parseXML(deviceFile()) : nullptr;
    auto err = h.manager.initialise(1,2,saved.get(),true);
    h.manager.addAudioCallback(&h);
    h.manager.addMidiInputDeviceCallback({},&h);
    h.startTimerHz(100);
    h.started = true;
    return err;
}
void LiveEngine::setMuted(bool v) {
    if (v) { impl->gate.mute(); impl->stopLearn(); return; }
    const auto state = impl->gate.snapshot();
    if (impl->fresh(impl->working)) impl->gate.enable(state);
}
bool LiveEngine::muted() const { return !live::OutputGate::isEnabled(impl->gate.snapshot()); }
bool LiveEngine::autoResume() const { return impl->autoResume.load(); }
String LiveEngine::setAutoResume(bool enabled) {
    impl->gate.cancelRecovery();
    if (impl->started) {
        XmlElement settings("RECOVERY");
        settings.setAttribute("enabled",enabled ? 1 : 0);
        if (folder().createDirectory().failed() || !settings.writeTo(recoveryFile())) {
            impl->autoResume.store(false);
            return "Could not save recovery settings. Auto-resume OFF for this session only.";
        }
    }
    impl->autoResume.store(enabled);
    return {};
}
void LiveEngine::setInputChannel(int index) {
    if (impl->guitar.exchange(std::max(0,index)) != std::max(0,index)) impl->gate.cancelRecovery();
}
int LiveEngine::inputChannel() const { return impl->guitar.load(); }
int LiveEngine::blockSize() const { return impl->block.load(); }
double LiveEngine::sampleRate() const { return live::OutputGate::isOnline(impl->gate.snapshot()) ? impl->rate.load() : 0.0; }
int LiveEngine::deviceLatency() const { return impl->ioLatency.load(); }
int LiveEngine::pluginLatency() const { return impl->working->latency(); }
float LiveEngine::inputPeak() const { return impl->inPeak.exchange(0.f); }
float LiveEngine::peak() const { return impl->outPeak.exchange(0.f); }
void LiveEngine::setEffectMeters(bool enabled) {
    impl->effectMeters.store(enabled,std::memory_order_relaxed);
    for (const auto& chain : impl->pool)
        for (auto& meter : chain->meters) {
            meter.in.store(0.f,std::memory_order_relaxed);
            meter.out.store(0.f,std::memory_order_relaxed);
        }
}
LiveEngine::EffectPeaks LiveEngine::takeEffectPeaks(int index) {
    auto& chain = *impl->working;
    if (!isPositiveAndBelow(index,int(chain.nodes.size()))) return {};
    auto& meter = chain.meters[size_t(index)];
    return {meter.in.exchange(0.f,std::memory_order_relaxed),meter.out.exchange(0.f,std::memory_order_relaxed)};
}
int LiveEngine::activeSlot() const { return impl->selected; }
bool LiveEngine::chainApplied() const {
    return impl->renderedChain.load(std::memory_order_relaxed)==impl->working->id;
}
bool LiveEngine::activeRenderFailed() const {
    return impl->activeRenderFailed.load(std::memory_order_relaxed);
}
String LiveEngine::status() const {
    if (activeRenderFailed()) return "Active VST failed: affected chain silenced. Check effects or switch presets.";
    if (impl->working->compensationStale.load(std::memory_order_relaxed))
        return "PDC paused: VST latency changed. Open the PDC menu to refresh or turn it off.";
    return impl->notice;
}
bool LiveEngine::delayCompensation() const { return impl->working->compensate; }
bool LiveEngine::delayCompensationNeedsRefresh() const {
    return impl->working->compensationStale.load(std::memory_order_relaxed);
}
String LiveEngine::setDelayCompensation(bool enabled) {
    auto& h = *impl;
    if (enabled==h.working->compensate && !delayCompensationNeedsRefresh()) return {};
    String error;
    if (auto* c = h.make(h.working->snapshot(),error,enabled)) h.select(c,-1);
    return error;
}
String LiveEngine::presetName(int slot) const { return valid(slot) ? impl->names[slot] : String(); }
bool LiveEngine::ready(int slot) const { return valid(slot) && impl->fresh(impl->slots[slot]); }
std::vector<LiveEngine::PluginInfo> LiveEngine::plugins() const {
    std::vector<PluginInfo> list;
    const auto& chain = *impl->working;
    for (size_t i=0;i<chain.nodes.size();++i) {
        const auto& n = chain.nodes[i];
        const auto enabled = chain.ends.size()>1 && std::find(chain.ends.begin(),chain.ends.end(),int(i))!=chain.ends.end();
        list.push_back({n.effect.desc.name,n.effect.bypass,n.plugin->getLatencySamples(),
                        n.effect.source,n.effect.mode,enabled,n.effect.returnLevel,n.effect.inputGain,n.effect.outputGain});
    }
    return list;
}

String LiveEngine::addPlugin(const File& f) {
    const auto formatName=hostfile::formatForPath(f.getFullPathName());
    if (!f.exists() || formatName.isEmpty()) return "Choose a VST3 or Windows x64 VST2 DLL";
    if (formatName=="VST") {
        if (auto error=hostfile::checkLegacyDll(f); error.isNotEmpty()) return error;
    }
    if (impl->working->nodes.size() >= maxEffects) return "32 effects maximum";
    OwnedArray<PluginDescription> types;
    for (auto* format : impl->formats.getFormats())
        if (format->getName()==formatName) {
            format->findAllTypesForFile(types,f.getFullPathName());
            break;
        }
    String firstError;
    for (auto* desc : types) {
        // JUCE's VST3 moduleinfo.json scan reports 0/0 for unknown channel counts.
        // For that case let make() validate the actual instance's buses.
        const bool unknownChannels = desc->numInputChannels == 0 && desc->numOutputChannels == 0;
        if (desc->isInstrument || (!unknownChannels
            && (desc->numInputChannels < 1 || desc->numOutputChannels < 1))) continue;
        auto patch = impl->working->snapshot();
        patch.push_back({*desc,{},false});
        auto error = impl->replace(std::move(patch));
        if (error.isEmpty() || !unknownChannels) return error;
        if (firstError.isEmpty()) firstError = std::move(error);
    }
    return firstError.isNotEmpty() ? firstError : "No compatible audio effect in " + f.getFileName();
}
String LiveEngine::movePlugin(int i, int delta) {
    auto patch = impl->working->snapshot();
    if (i<0 || i>=int(patch.size()) || (delta!=1 && delta!=-1) ||
        i+delta<0 || i+delta>=int(patch.size())) return "Cannot move this effect";
    auto moved = [i,delta](int index) { return index==i ? i+delta : index==i+delta ? i : index; };
    for (auto& fx : patch) if (fx.source>=0) fx.source = moved(fx.source);
    std::swap(patch[size_t(i)],patch[size_t(i+delta)]);
    for (int j=0;j<int(patch.size());++j)
        if (patch[size_t(j)].source>=j) return "Move would put an effect before its input source";
    return impl->replace(std::move(patch));
}
String LiveEngine::removePlugin(int i) {
    auto patch = impl->working->snapshot();
    if (i<0 || i>=int(patch.size())) return "Select an effect";
    eraseEffect(patch,i);
    return impl->replace(std::move(patch));
}
String LiveEngine::setRouting(int effect,int source,RouteMode mode) {
    if (!isPositiveAndBelow(effect,int(impl->working->nodes.size())) || source<previousEffect
        || source>=effect || int(mode)<0 || int(mode)>3) return "Invalid routing";
    auto patch = impl->working->snapshot();
    patch[size_t(effect)].source = source;
    patch[size_t(effect)].mode = mode;
    return impl->replace(std::move(patch));
}
String LiveEngine::setSend(int source,int destination,bool enabled) {
    if (!isPositiveAndBelow(destination,int(impl->working->nodes.size())) || source<hostInput
        || source>=destination) return "Invalid destination";
    const auto& target = impl->working->nodes[size_t(destination)].effect;
    if (!enabled && routeSource(destination,target.source)!=source) return {};
    return setRouting(destination, enabled ? source : hostInput,target.mode);
}
String LiveEngine::setReturnLevel(int effect,int tenthsDb) {
    auto& chain = *impl->working;
    if (tenthsDb<minReturnLevel || tenthsDb>maxReturnLevel)
        return "Return level out of range";
    if (chain.ends.size()<2 || std::find(chain.ends.begin(),chain.ends.end(),effect)==chain.ends.end())
        return "Select the end of a parallel path";
    const auto i = size_t(effect);
    if (chain.nodes[i].effect.returnLevel==tenthsDb) return {};
    if (auto error = detachPresetForEditing(); error.isNotEmpty()) return error;
    chain.nodes[i].effect.returnLevel = tenthsDb;
    chain.returnTarget[i].store(Chain::levelGain(tenthsDb),std::memory_order_relaxed);
    return {};
}

String LiveEngine::setEffectGain(int index,bool input,int db10) {
    auto& chain = *impl->working;
    if (!isPositiveAndBelow(index,int(chain.nodes.size())) || db10<minReturnLevel || db10>maxReturnLevel)
        return "Invalid effect gain";
    const auto i = size_t(index);
    auto& effect = chain.nodes[i].effect;
    auto& saved = input ? effect.inputGain : effect.outputGain;
    if (saved==db10) return {};
    if (auto error = detachPresetForEditing(); error.isNotEmpty()) return error;
    saved = db10;
    auto& trim = input ? chain.gains[i].in : chain.gains[i].out;
    trim.target.store(FxGain::linear(db10),std::memory_order_relaxed);
    return {};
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
    if (auto error = detachPresetForEditing(); error.isNotEmpty()) return error;
    auto& node = h.working->nodes[size_t(i)];
    auto& plugin = *node.plugin;
    if (auto* editor = h.findEditor(&plugin)) {
        editor->setVisible(true);
        editor->toFront(true);
    } else {
        auto window = std::make_unique<Editor>(plugin,node.effect.simpleEditor,i,[this] { setMuted(true); });
        if (auto* display = Desktop::getInstance().getDisplays().getDisplayForRect(window->getBounds())) {
            const int offset = 26*int(h.editors.size()%8);
            const auto bounds = window->getBounds().translated(offset,offset);
            window->setBounds(bounds.constrainedWithin(display->userArea.withSizeKeepingCentre(
                std::max(display->userArea.getWidth(),bounds.getWidth()),
                std::max(display->userArea.getHeight(),bounds.getHeight()))));
        }
        h.editors.push_back(std::move(window));
    }
    return {};
}

String LiveEngine::detachPresetForEditing() {
    auto& h = *impl;
    // Rebuild from the saved slot, not from the live pedal position.
    if (valid(h.selected) && h.slots[h.selected]==h.working)
        if (auto error = preload(h.selected); error.isNotEmpty()) return error;
    h.selected = -1;
    return {};
}

std::vector<LiveEngine::MidiTarget> LiveEngine::midiTargets(int effect) const {
    std::vector<MidiTarget> result;
    if (!isPositiveAndBelow(effect,int(impl->working->nodes.size()))) return result;
    auto& node = impl->working->nodes[size_t(effect)];
    for (auto* p : node.plugin->getParameters()) {
        auto* parameter = dynamic_cast<HostedAudioProcessorParameter*>(p);
        if (!parameter || !parameter->isAutomatable()) continue;
        const auto id = parameter->getParameterID();
        if (id.isEmpty()) continue;
        const auto& bindings = node.effect.bindings;
        auto it = std::find_if(bindings.begin(),bindings.end(),[&](const auto& b) { return b.id==id; });
        result.push_back({id,p->getName(48),it==bindings.end() ? -1 : live::MidiControls::channel(it->key),
                          it==bindings.end() ? -1 : live::MidiControls::controller(it->key)});
    }
    return result;
}

bool LiveEngine::isMidiLearning(int effect) const { return impl->learnEffect==effect && effect>=0; }
String LiveEngine::midiSummary(int effect) const {
    if (isMidiLearning(effect))
        return impl->learnParameter.isEmpty() ? "Move VST knob" : "Move MIDI pedal";
    if (!isPositiveAndBelow(effect,int(impl->working->nodes.size()))) return {};
    const auto& bindings = impl->working->nodes[size_t(effect)].effect.bindings;
    if (bindings.empty()) return {};
    const auto key = bindings.back().key;
    return "CH " + String(live::MidiControls::channel(key)) + " / CC "
        + String(live::MidiControls::controller(key))
        + (bindings.size()>1 ? "  +" + String(int(bindings.size())-1) : String());
}
void LiveEngine::cancelMidiLearn() {
    if (impl->learnEffect>=0) { impl->stopLearn(); impl->notice.clear(); }
}
bool LiveEngine::isCurrentChain(std::uint64_t serial) const { return serial==impl->chainSerial; }
std::uint64_t LiveEngine::chainSerial() const { return impl->chainSerial; }

String LiveEngine::armMidiLearn(int effect,const String& parameterId) {
    auto& h = *impl;
    if (!isPositiveAndBelow(effect,int(h.working->nodes.size()))) return "Select an effect";
    auto& node = h.working->nodes[size_t(effect)];
    auto* parameter = parameterId.isEmpty() ? nullptr : hosted(*node.plugin,parameterId);
    if (!parameterId.isEmpty() && !parameter) return "This parameter is not available for MIDI Learn";
    if (parameterId.isEmpty()) {
        if (auto error = openEditor(effect); error.isNotEmpty()) return error;
    } else {
        if (auto error = detachPresetForEditing(); error.isNotEmpty()) return error;
    }
    cancelMidiLearn();
    h.learnEffect = effect;
    h.learnParameter = parameterId;
    h.learnUntil = Time::getMillisecondCounterHiRes()+20000;
    if (!parameter) {
        h.listened = node.plugin.get();
        h.listened->addListener(&h);
        h.controls.waitForKnob();
        h.notice = "Move a knob in the plug-in, then move the MIDI pedal";
    } else {
        h.controls.waitForCc();
        h.notice = "Move MIDI pedal for " + parameter->getName(48);
    }
    return {};
}

String LiveEngine::removeMidiBinding(int effect,const String& id) {
    auto& h = *impl;
    if (!isPositiveAndBelow(effect,int(h.working->nodes.size()))) return "Select an effect";
    if (auto error = detachPresetForEditing(); error.isNotEmpty()) return error;
    h.stopLearn();
    auto& bindings = h.working->nodes[size_t(effect)].effect.bindings;
    std::erase_if(bindings,[&](const auto& b) { return b.id==id; });
    h.notice = "MIDI assignment removed. Save preset to keep the change.";
    return {};
}

String LiveEngine::savePreset(int slot,const String& name) {
    const auto title = name.trim();
    if (!valid(slot) || title.isEmpty() || title.length()>48) return "Enter a preset name (1-48 characters)";
    auto patch = impl->working->snapshot();
    XmlElement xml("LIVE_PRESET");
    const bool routed = std::any_of(patch.begin(),patch.end(),[](const auto& fx) {
        return fx.source!=previousEffect || fx.mode!=RouteMode::stereo;
    });
    const bool compensate = impl->working->compensate;
    const bool levels = std::any_of(patch.begin(),patch.end(),[](const auto& fx) { return fx.returnLevel!=0; });
    const bool trims = std::any_of(patch.begin(),patch.end(),[](const auto& fx) { return fx.inputGain!=0 || fx.outputGain!=0 || fx.simpleEditor; });
    xml.setAttribute("version",trims ? 5 : levels ? 4 : compensate ? 3 : routed ? 2 : 1);
    if (compensate) xml.setAttribute("pdc",1);
    xml.setAttribute("name",title);
    for (auto& e : patch) {
        auto* element = xml.createNewChildElement("effect");
        element->setAttribute("bypass",e.bypass);
        element->setAttribute("state",e.state.toBase64Encoding());
        if (routed || compensate || levels || trims) {
            element->setAttribute("source",e.source);
            element->setAttribute("route",int(e.mode));
        }
        if (e.returnLevel!=0) element->setAttribute("returnDb10",e.returnLevel);
        if (e.inputGain!=0) element->setAttribute("inDb10",e.inputGain);
        if (e.outputGain!=0) element->setAttribute("outDb10",e.outputGain);
        if (e.simpleEditor) element->setAttribute("simpleEditor",1);
        element->addChildElement(e.desc.createXml().release());
        for (auto& b : e.bindings) {
            auto* map = element->createNewChildElement("midi");
            map->setAttribute("param",b.id);
            map->setAttribute("ch",live::MidiControls::channel(b.key));
            map->setAttribute("cc",live::MidiControls::controller(b.key));
            map->setAttribute("value",String(b.savedValue,9));
        }
    }
    String error;
    auto* copy = impl->make(std::move(patch),error,compensate);
    if (!copy) return error;
    auto path = impl->pathFor(slot);
    auto text = xml.toString();
    if (text.getNumBytesAsUTF8() > 64*1024*1024) return "Preset exceeds 64 MiB";
    if (path.getParentDirectory().createDirectory().failed() || !path.replaceWithText(text))
        return "Cannot write " + path.getFullPathName();
    impl->slots[slot] = copy;
    impl->names[slot] = title;
    impl->selected = slot;
    return {};
}
namespace {
// Read and validate the entire snapshot before instantiating native code.
String readSnapshot(const File& path, Patch& patch, String& name, String& text, bool requirePlugin = true, bool* compensation = nullptr) {
    if (!path.existsAsFile()) return "Preset file not found";
    if (path.getSize() > 64*1024*1024) return "Preset exceeds 64 MiB";
    text = path.loadFileAsString();
    if (text.containsIgnoreCase("<!DOCTYPE") || text.containsIgnoreCase("<!ENTITY"))
        return "Unsupported preset XML";
    auto xml = parseXML(text);
    if (!xml || !xml->hasTagName("LIVE_PRESET") || (!xml->compareAttribute("version","1") && !xml->compareAttribute("version","2") && !xml->compareAttribute("version","3") && !xml->compareAttribute("version","4") && !xml->compareAttribute("version","5")))
        return "Invalid preset or unsupported version";
    const bool trims = xml->compareAttribute("version","5");
    const bool levels = trims || xml->compareAttribute("version","4");
    const bool pdc = xml->compareAttribute("version","3") || (levels && xml->compareAttribute("pdc","1"));
    if ((pdc && !xml->compareAttribute("pdc","1")) || (!pdc && xml->hasAttribute("pdc")))
        return "Invalid PDC setting";
    if (compensation) *compensation = pdc;
    name = xml->getStringAttribute("name").trim();
    if (name.isEmpty() || name.length()>48) return "Invalid preset name";
    for (auto* child : xml->getChildIterator()) {
        Effect e;
        auto* desc = child->getFirstChildElement();
        if (patch.size()>=maxEffects || !child->hasTagName("effect") || !desc ||
            child->getNumChildElements()>int(maxMidiBindings)+1 || !child->hasAttribute("state") ||
            !(child->compareAttribute("bypass","0") || child->compareAttribute("bypass","1")) ||
            !e.desc.loadFromXml(*desc) || e.desc.pluginFormatName.isEmpty() || e.desc.isInstrument ||
            !File::isAbsolutePath(e.desc.fileOrIdentifier) ||
            e.desc.fileOrIdentifier.startsWith("\\\\") || e.desc.fileOrIdentifier.startsWith("//") ||
            hostfile::formatForPath(e.desc.fileOrIdentifier)!=e.desc.pluginFormatName ||
            (requirePlugin && !File(e.desc.fileOrIdentifier).exists())) return "Missing or invalid VST plug-in in preset";
        if (pdc || levels || xml->compareAttribute("version","2")) {
            const auto source = child->getStringAttribute("source");
            const auto route = child->getStringAttribute("route");
            if (!decimal(source,LiveEngine::previousEffect,int(patch.size())-1) || !decimal(route,0,3))
                return "Invalid effect routing";
            e.source = source.getIntValue();
            e.mode = static_cast<LiveEngine::RouteMode>(route.getIntValue());
        } else if (child->hasAttribute("source") || child->hasAttribute("route")) return "Invalid preset routing version";
        if (child->hasAttribute("returnDb10")) {
            const auto level = child->getStringAttribute("returnDb10");
            if (!levels || !decimal(level,LiveEngine::minReturnLevel,LiveEngine::maxReturnLevel))
                return "Invalid return level";
            e.returnLevel = level.getIntValue();
        }
        auto readTrim = [&](const char* key,int& value) {
            if (!child->hasAttribute(key)) return true;
            const auto number = child->getStringAttribute(key);
            if (!trims || !decimal(number,LiveEngine::minReturnLevel,LiveEngine::maxReturnLevel)) return false;
            value = number.getIntValue();
            return true;
        };
        if (!readTrim("inDb10",e.inputGain) || !readTrim("outDb10",e.outputGain))
            return "Invalid effect gain";
        if (child->hasAttribute("simpleEditor")) {
            if (!trims || !child->compareAttribute("simpleEditor","1")) return "Invalid editor preference";
            e.simpleEditor = true;
        }
        const auto state = child->getStringAttribute("state");
        if (state.getLargeIntValue() < 0 || state.getLargeIntValue() > state.length() ||
            !e.state.fromBase64Encoding(state) || e.state.toBase64Encoding()!=state)
            return "Corrupt plug-in state";
        for (auto* map=desc->getNextElement(); map; map=map->getNextElement()) {
            const auto id = map->getStringAttribute("param");
            const auto ch = map->getStringAttribute("ch");
            const auto cc = map->getStringAttribute("cc");
            const auto value = map->getStringAttribute("value");
            // Canonical decimal in [0,1]; keep old presets with no mappings compatible.
            const auto number = value.getFloatValue();
            if (!map->hasTagName("midi") || map->getFirstChildElement() || id.isEmpty() || id.length()>128
                || !decimal(ch,1,16) || !decimal(cc,0,119) || !std::isfinite(number) || number<0 || number>1
                || value!=String(number,9)
                || std::any_of(e.bindings.begin(),e.bindings.end(),[&](const auto& b) { return b.id==id; }))
                return "Invalid MIDI assignment in preset";
            e.bindings.push_back({id,live::MidiControls::key(ch.getIntValue(),cc.getIntValue()),number});
        }
        e.bypass = child->getBoolAttribute("bypass");
        patch.push_back(std::move(e));
    }
    return {};
}
bool writeSnapshot(const File& path, const String& text, bool overwrite) {
    if (text.getNumBytesAsUTF8() > 64*1024*1024 || path.isDirectory()) return false;
    if (path.getParentDirectory().createDirectory().failed()) return false;
    TemporaryFile staging(path, TemporaryFile::useHiddenFile);
    const auto& temporary = staging.getFile();
    if (!temporary.appendData(text.toRawUTF8(),text.getNumBytesAsUTF8()) ||
        temporary.getSize()!=static_cast<int64>(text.getNumBytesAsUTF8()) ||
        temporary.loadFileAsString()!=text) return false;
   #if JUCE_WINDOWS
    // The destination may have appeared while we were staging the write.
    // MoveFileEx without REPLACE_EXISTING fails atomically in that case.
    if (!overwrite) return ::MoveFileExW(temporary.getFullPathName().toWideCharPointer(),
                                         path.getFullPathName().toWideCharPointer(),0) != FALSE;
   #else
    if (!overwrite && path.exists()) return false;
   #endif
    return staging.overwriteTargetFileWithTemporary();
}
} // namespace

String LiveEngine::exportPreset(int slot, const File& destination, bool overwrite) const {
    if (!valid(slot)) return "Invalid slot";
    if (!destination.hasFileExtension("xml") || destination.isAChildOf(folder()))
        return "Choose an XML file outside the host settings folder";
    Patch patch;
    String name, text;
    if (auto error = readSnapshot(impl->pathFor(slot),patch,name,text,false); error.isNotEmpty()) return error;
    if (!writeSnapshot(destination,text,overwrite)) return "Cannot export file (exists or not writable)";
    return {};
}

String LiveEngine::importPreset(int slot, const File& source, bool overwrite) {
    if (!valid(slot)) return "Invalid slot";
    const auto path = impl->pathFor(slot);
    if (path.exists() && !overwrite) return "Confirm replacing the existing slot";
    Patch patch;
    String name, text;
    bool compensate = false;
    if (auto error = readSnapshot(source,patch,name,text,true,&compensate); error.isNotEmpty()) return error;
    String error;
    auto* loaded = impl->make(std::move(patch),error,compensate);
    if (!loaded) return error;
    if (!writeSnapshot(path,text,overwrite)) return "Cannot save imported preset";
    // Never publish from import: a live chain keeps playing until explicit recall.
    if (impl->selected == slot) impl->selected = -1;
    impl->slots[slot] = loaded;
    impl->names[slot] = name;
    return {};
}

String LiveEngine::preload(int slot) {
    if (!valid(slot)) return "Invalid slot";
    Patch patch;
    String name, text;
    bool compensate = false;
    if (auto error = readSnapshot(impl->pathFor(slot),patch,name,text,true,&compensate); error.isNotEmpty()) return error;
    String error;
    auto* loaded = impl->make(std::move(patch),error,compensate);
    if (!loaded) return error;
    impl->slots[slot] = loaded;
    impl->names[slot] = name;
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
int LiveEngine::runOfflineTest(const String& benchmarkCsv) {
   #if JUCE_WINDOWS
    // Inspect file headers only; do not instantiate either ordinary system DLL.
    const auto windows=File::getSpecialLocation(File::windowsSystemDirectory).getParentDirectory();
    auto ordinary=windows.getChildFile("System32/kernel32.dll");
    if (hostfile::checkLegacyDll(ordinary).isEmpty()) return 163;
    auto x86=windows.getChildFile("SysWOW64/kernel32.dll");
    if (x86.existsAsFile() && !hostfile::checkLegacyDll(x86).contains("x64")) return 164;
    TemporaryFile textDll(".dll");
    if (!textDll.getFile().replaceWithText("not a PE image") || hostfile::checkLegacyDll(textDll.getFile()).isEmpty()) return 165;
   #endif
    {
        struct Passthrough final : AudioPluginInstance {
            Passthrough() : AudioPluginInstance(BusesProperties()
                .withInput("In",AudioChannelSet::stereo(),true)
                .withOutput("Out",AudioChannelSet::stereo(),true)) {}
            void fillInPluginDescription(PluginDescription&) const override {}
            const String getName() const override { return "Passthrough"; }
            void prepareToPlay(double,int) override {}
            void releaseResources() override {}
            int poisonChannel=-1;
            float poison=0.f;
            void processBlock(AudioBuffer<float>& buf,MidiBuffer&) override {
                if(poisonChannel>=0) buf.setSample(poisonChannel,buf.getNumSamples()-1,poison);
            }
            double getTailLengthSeconds() const override { return 0.; }
            bool acceptsMidi() const override { return false; }
            bool producesMidi() const override { return false; }
            AudioProcessorEditor* createEditor() override { return nullptr; }
            bool hasEditor() const override { return false; }
            int getNumPrograms() override { return 1; }
            int getCurrentProgram() override { return 0; }
            void setCurrentProgram(int) override {}
            const String getProgramName(int) override { return {}; }
            void changeProgramName(int,const String&) override {}
            void getStateInformation(MemoryBlock&) override {}
            void setStateInformation(const void*,int) override {}
        };

        if (!benchmarkCsv.isEmpty()) {
            // Device-free reproduction of the host's active real-time callback.
            LiveEngine host;
            auto& h = *host.impl;
            constexpr int frames=128;
            std::array<float,frames> x{}, y{}, z{};
            for(int i=0;i<frames;++i) x[i]=float((i*37)%61-30)/64.f;
            const float* in[]{x.data()}; float* out[]{y.data(),z.data()};
            String csv="stages,meters,block,median_ns_per_callback\n";
            h.rate.store(48000); h.block.store(frames); h.a.setSize(2,frames); h.b.setSize(2,frames);
            h.gate.enable(h.gate.started().after);
            if(auto* prior=h.pending.take()) prior->pins.fetch_sub(1);
            for(int count : {0,1,8}) for(bool meters : {false,true}) {
                Chain c; c.rate=48000; c.block=frames;
                for(int i=0;i<count;++i) c.nodes.emplace_back().plugin=std::make_unique<Passthrough>();
                c.prepareRouting();
                h.current=&c; h.effectMeters.store(meters);
                std::array<double,9> times{};
                for(int trial=-1;trial<9;++trial) {
                    auto start=std::chrono::steady_clock::now();
                    for(int k=0;k<4096;++k)
                        h.audioDeviceIOCallbackWithContext(in,1,out,2,frames,{});
                    auto end=std::chrono::steady_clock::now();
                    if(y!=x || z!=x || h.activeRenderFailed.load()) return 208;
                    if(trial>=0) times[trial]=std::chrono::duration<double,std::nano>(end-start).count()/4096.;
                }
                std::sort(times.begin(),times.end());
                csv << count << "," << int(meters) << "," << frames << "," << String(times[4],2) << "\n";
                h.current=nullptr;
            }
            return File(benchmarkCsv).replaceWithText(csv) ? 0 : 209;
        }
        // An invalid sample from an active processor must mute the whole block,
        // even at a non-vector tail; it must not leak the dry path.
        {
            LiveEngine test;
            auto& h=*test.impl;
            constexpr int frames=37;
            Chain probe; probe.rate=48000; probe.block=frames;
            auto fx=std::make_unique<Passthrough>();
            auto* source=fx.get(); probe.nodes.emplace_back().plugin=std::move(fx);
            probe.prepareRouting(); h.rate.store(48000); h.block.store(frames);
            h.a.setSize(2,frames); h.b.setSize(2,frames);
            h.gate.enable(h.gate.started().after);
            if(auto* prior=h.pending.take()) prior->pins.fetch_sub(1);
            h.current=&probe;
            std::array<float,frames> dry{},l{},r{}; dry.fill(.25f);
            const float* in[]={dry.data()}; float* out[]={l.data(),r.data()};
            for(int ch : {0,1}) for(float poison : {std::numeric_limits<float>::infinity(),
                std::numeric_limits<float>::quiet_NaN()}) {
                source->poisonChannel=ch; source->poison=poison;
                h.audioDeviceIOCallbackWithContext(in,1,out,2,frames,{});
                if(!h.activeRenderFailed.load() || l!=std::array<float,frames>{} || r!=l) return 210;
            }
            source->poisonChannel=-1;
            h.audioDeviceIOCallbackWithContext(in,1,out,2,frames,{});
            if(h.activeRenderFailed.load() || l!=dry || r!=dry) return 211;
            h.current=nullptr;
        }
        Chain chain;
        chain.rate = 48000;
        chain.block = 64;
        for (int i=0;i<2;++i) {
            auto& node = chain.nodes.emplace_back();
            node.plugin = std::make_unique<Passthrough>();
            node.effect.source = hostInput;
        }
        auto& leftEffect = chain.nodes[0].effect;
        leftEffect.mode = RouteMode::left;
        leftEffect.inputGain = -120;
        leftEffect.outputGain = -60;
        chain.prepareRouting();
        AudioBuffer<float> signal(2,64);
        const auto gainMatches = [](float x,float y) { return std::abs(x-y)<1.e-6f; };
        const auto render = [&] {
            for (int i=0;i<64;++i) {
                signal.setSample(0,i,.25f);
                signal.setSample(1,i,-.125f);
            }
            return chain.render(signal,64,true,true);
        };
        const float trimmedIn = .25f*.25118864f;     // -12 dB
        const float trimmedOut = trimmedIn*.50118723f; // -6 dB
        const float expectedLeft = .5f*(trimmedOut+.25f);
        if (!render() || !gainMatches(chain.meters[0].in.load(),trimmedIn)
            || !gainMatches(chain.meters[0].out.load(),trimmedOut)
            || !gainMatches(chain.meters[1].in.load(),.25f) || !gainMatches(chain.meters[1].out.load(),.25f)) return 138;
        for (int i=0;i<64;++i)
            if (!gainMatches(signal.getSample(0,i),expectedLeft) || signal.getSample(1,i)!=-.125f) return 139;

        // The OUT ramp changes only the left branch; 5 ms at 48 kHz is 240 frames.
        chain.gains[0].out.target.store(1.f);
        const float targetLeft = .5f*(trimmedIn+.25f);
        if (!render() || signal.getSample(0,0)<=expectedLeft || signal.getSample(0,63)>=targetLeft
            || signal.getSample(1,63)!=-.125f) return 140;
        for (int i=0;i<3;++i) if (!render()) return 141;
        if (!gainMatches(signal.getSample(0,63),targetLeft)) return 142;

        leftEffect.bypass = true;
        if (!render()) return 143;
        for (int i=0;i<64;++i)
            if (signal.getSample(0,i)!=.25f || signal.getSample(1,i)!=-.125f) return 144;
    }
    {
        Chain chain;
        chain.rate = 48000;
        chain.ends = {0,1};
        chain.stages.resize(2);
        for (auto& stage : chain.stages) {
            stage.setSize(2,64);
            for (int i=0;i<64;++i) {
                stage.setSample(0,i,.5f);
                stage.setSample(1,i,-.25f);
            }
        }
        AudioBuffer<float> result(2,64);
        chain.initReturn(0,0);
        chain.initReturn(1,0);
        chain.mixReturns(result,64);
        if (result.getSample(0,0)!=.5f || result.getSample(1,0)!=-.25f) return 92;
        chain.returnTarget[1].store(Chain::levelGain(-60));
        chain.mixReturns(result,64);
        if (!(result.getSample(0,0)<.5f && result.getSample(0,0)>result.getSample(0,63))) return 93;
        for (int i=0;i<3;++i) chain.mixReturns(result,64);
        const auto expected = .25f*(1.f+Chain::levelGain(-60));
        if (std::abs(result.getSample(0,63)-expected)>1.e-6f
            || std::abs(result.getSample(1,63)+expected*.5f)>1.e-6f) return 94;
    }
    const auto deletionMatches = [](std::initializer_list<int> before,int erased,std::initializer_list<int> after) {
        Patch patch(before.size());
        size_t i = 0;
        for (int source : before) patch[i++].source = source;
        eraseEffect(patch,erased);
        if (patch.size()!=after.size()) return false;
        i = 0;
        for (int source : after) if (patch[i++].source!=source) return false;
        return true;
    };
    constexpr int prev = previousEffect, inputSource = hostInput;
    if (!deletionMatches({prev,prev,prev},1,{prev,prev})
        || !deletionMatches({prev,prev,prev},0,{prev,prev})
        || !deletionMatches({prev,inputSource,prev},1,{prev,inputSource})
        || !deletionMatches({prev,inputSource,1},1,{prev,inputSource})
        || !deletionMatches({prev,prev,0,prev,2,3},2,{prev,prev,0,0,2})) return 73;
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
    if (!process(.25f) || !h.incoming || engine.activeSlot()!=127 || engine.chainApplied()) return 8;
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

    Route route{"ASIO","Interface","Guitar","Monitor",BigInteger(3),BigInteger(3),44100,64};
    h.beginRoute(route,0);
    if (engine.autoResume() || !process(0.f)) return 41;
    engine.setMuted(false);
    h.audioDeviceStopped();
    h.beginRoute(route,0);
    if (!process(0.f)) return 42;
    engine.setAutoResume(true);
    h.audioDeviceStopped();
    h.beginRoute(route,0);
    if (!process(0.f)) return 43; // previously muted
    engine.setMuted(false);
    h.audioDeviceError("drop");
    h.audioDeviceStopped();
    h.beginRoute(route,0);
    if (!engine.muted() || !process(.25f) || engine.muted()) return 44;
    h.audioDeviceStopped();
    h.beginRoute(route,0);
    engine.setMuted(true); // Esc between device restart and first render
    if (!process(0.f)) return 45;
    engine.setMuted(false);
    h.audioDeviceStopped();
    engine.setMuted(true); // Audio + MIDI during the interruption
    h.beginRoute(route,0);
    if (!process(0.f)) return 46;
    engine.setMuted(false);
    h.audioDeviceStopped();
    for (int j=0;j<10000;++j) h.audioDeviceStopped(); // no clock or retry limit
    h.beginRoute(route,0);
    if (!process(.25f) || engine.muted()) return 47;
    for (int i=0;i<8;++i) {
        h.beginRoute(route,0);
        engine.setMuted(false);
        h.audioDeviceStopped();
        auto different = route;
        switch (i) {
            case 0: different.driver.clear(); break;
            case 1: different.input = "Other"; break;
            case 2: different.output = "Other"; break;
            case 3: different.device = "Other"; break;
            case 4: different.inputs = BigInteger(5); break;
            case 5: different.outputs = BigInteger(5); break;
            case 6: different.rate = 48000; break;
            case 7: different.block = 128; break;
        }
        h.beginRoute(different,0);
        if (!process(0.f) || !engine.muted()) return 48+i;
    }
    h.audioDeviceStopped();
    h.beginRoute(route,0);
    h.timerCallback();
    engine.setMuted(false);
    if (!process(.25f)) return 74;
    h.audioDeviceStopped();
    h.beginRoute(route,0);
    input[0] = nullptr;
    if (!process(0.f) || !engine.muted()) return 75;
    input[0] = dry.data();
    output[0] = nullptr;
    h.audioDeviceIOCallbackWithContext(input,2,output,2,frames,{});
    if (!engine.muted() || right.front()!=0.f) return 76;
    output[0] = left.data();
    if (!process(.25f) || engine.muted()) return 77;
    h.audioDeviceStopped();
    h.beginRoute(route,0);
    input[0] = nullptr;
    if (!process(0.f)) return 78;
    h.audioDeviceStopped();
    h.beginRoute(route,0);
    input[0] = dry.data();
    if (!process(.25f) || engine.muted()) return 79;
    h.audioDeviceStopped();
    h.beginRoute(route,0);
    input[0] = nullptr;
    if (!process(0.f) || !engine.muted()) return 80;
    engine.setMuted(true);
    input[0] = dry.data();
    if (!process(0.f) || !engine.muted()) return 81;
    engine.setMuted(false);
    h.slots[2] = h.make({},error);
    pc(2);
    if (!process(.25f) || !h.incoming) return 82;
    h.audioDeviceStopped();
    h.beginRoute(route,0);
    if (!process(.25f) || engine.muted() || h.current != h.slots[2]) return 83;

    // A previous JUCE DEVICESETUP may explicitly select more outputs than
    // the current stereo-only Setup dialog offers. The extra output stays
    // silent, but its missing buffer must not unlock the live stereo pair.
    auto multichannel = route;
    multichannel.outputs = BigInteger(7);
    h.beginRoute(multichannel,0);
    engine.setMuted(false);
    h.audioDeviceStopped();
    h.beginRoute(multichannel,0);
    left.fill(9.f);
    right.fill(9.f);
    float* incompleteOutputs[] = {left.data(),right.data(),nullptr};
    h.audioDeviceIOCallbackWithContext(input,2,incompleteOutputs,3,frames,{});
    const auto silentBuffer = [](const auto& audio) {
        return std::all_of(audio.begin(),audio.end(),[](float sample) { return sample==0.f; });
    };
    if (!engine.muted() || !silentBuffer(left) || !silentBuffer(right)) return 138;

    std::array<float,frames> extra{};
    extra.fill(9.f);
    float* readyOutputs[] = {left.data(),right.data(),extra.data()};
    h.audioDeviceIOCallbackWithContext(input,2,readyOutputs,3,frames,{});
    if (engine.muted() || !silentBuffer(extra)
        || !std::all_of(left.begin(),left.end(),[](float sample) { return std::abs(sample-.25f)<1.e-6f; })
        || left != right) return 139;
    h.audioDeviceStopped();
    return 0;
}

// Opt-in only: opening a plug-in executes its native code. The sandbox here is
// for preset storage only, NOT for isolating untrusted plug-ins.
int LiveEngine::runLegacyRejectionTest(const File& effect,const File& instrument) {
    TemporaryFile saved(".xml"), redirected(".xml");
    LiveEngine host;
    auto& h=*host.impl;
    h.testFile=saved.getFile();
    if (host.addPlugin(effect).isNotEmpty() || host.savePreset(0,"Effect").isNotEmpty()) return 170;
    if (host.addPlugin(instrument).isEmpty() || host.plugins().size()!=1) return 171;
    const auto original=saved.getFile().loadFileAsString();
    auto xml=parseXML(original);
    auto* entry=xml ? xml->getFirstChildElement() : nullptr;
    auto* descriptor=entry ? entry->getFirstChildElement() : nullptr;
    if (!descriptor) return 172;
    descriptor->setAttribute("file",instrument.getFullPathName());
    // Still looks like the original stereo effect in XML, but it is a synth.
    if (!redirected.getFile().replaceWithText(xml->toString())
        || !host.importPreset(0,redirected.getFile(),true).contains("VST2 instruments")
        || saved.getFile().loadFileAsString()!=original || host.plugins().size()!=1) return 173;
    return 0;
}

int LiveEngine::runPluginTest(const File& trustedPlugin,const File& secondPlugin,double sampleRate) {
    TemporaryFile temp(".xml");
    LiveEngine host;
    auto& h = *host.impl;
    h.testFile = temp.getFile();
    h.rate.store(sampleRate);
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
        for (int k=0; k<int(sampleRate/128.); ++k) {
            for (int j=0;j<128;++j) in[j]=.1f*std::sin(float(2.*MathConstants<double>::pi*220.*(128*k+j)/sampleRate));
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
    const auto usingGainFixture=trustedPlugin.getFileNameWithoutExtension()=="livehost_test_gain";
    if (usingGainFixture) {
        // Check actual output rather than treating any non-silent host path as a pass.
        for (int i=0;i<128;++i)
            if (std::abs(left[i]-.5f*in[i])>1.e-6f || std::abs(right[i]-.5f*in[i])>1.e-6f) return 158;
        if (host.midiTargets(0).empty()) return 159;
    }
    if (secondPlugin!=File()) {
        if (host.addPlugin(secondPlugin).isNotEmpty() || !render()
            || host.savePreset(0,"Mixed VST2 and VST3").isNotEmpty()) return 160;
        const auto saved=h.testFile.loadFileAsString();
        if (!saved.contains("format=\"VST\"") || !saved.contains("format=\"VST3\"")
            || host.preload(0).isNotEmpty() || host.recall(0).isNotEmpty()
            || host.plugins().size()!=2 || !render()) return 161;
        TemporaryFile invalid(".xml");
        if (!invalid.getFile().replaceWithText(saved.replace("format=\"VST\"","format=\"VST3\""))
            || host.importPreset(1,invalid.getFile(),true).isEmpty()
            || host.plugins().size()!=2 || !render()) return 162;
        h.audioDeviceStopped();
        return 0;
    }
    {
        // Reject a suspended candidate without mixing its buffer or unpinning
        // the playing preset. The next control tick also restores rack/slot.
        const auto* previous = h.current;
        String candidateError;
        h.slots[127] = h.make(h.working->snapshot(),candidateError);
        if (!h.slots[127]) return 101;
        h.slots[127]->nodes[0].plugin->suspendProcessing(true);
        if (host.recall(127).isNotEmpty()) return 102;
        in.fill(.1f);
        h.audioDeviceIOCallbackWithContext(inputs,1,outputs,2,128,{});
        if (h.current!=previous || h.incoming || h.slots[127]->pins.load()!=0
            || h.rejectedChain.load()!=h.slots[127]->id) return 103;
        h.timerCallback();
        if (h.working!=previous || !host.status().contains("Switch cancelled") || !render()) return 104;
        AudioBuffer<float> invalidSignal(2,4);
        invalidSignal.clear();
        invalidSignal.setSample(1,3,std::numeric_limits<float>::infinity());
        if (!finiteSignal(invalidSignal,0,1,4) || finiteSignal(invalidSignal,0,2,4)) return 105;
    }
    {
        // A suspended active plug-in must not turn into a full-level dry route.
        auto& active = *h.current->nodes[0].plugin;
        active.suspendProcessing(true);
        in.fill(.1f);
        h.audioDeviceIOCallbackWithContext(inputs,1,outputs,2,128,{});
        for (auto* channel : outputs)
            for (int i=0; i<128; ++i)
                if (channel[i]!=0.f) return 130;
        if (!host.status().contains("Active VST failed")) return 131;
        active.suspendProcessing(false);
        if (!render() || host.status().contains("Active VST failed")) return 132;
    }
    host.setEffectMeters(true);
    if (!render()) return 99;
    const auto activePeaks = host.takeEffectPeaks(0);
    if (std::abs(activePeaks.in-.1f)>1.e-4f || activePeaks.out<=0.f
        || host.takeEffectPeaks(0).in!=0.f) return 100;
    if (host.setEffectGain(0,true,-120).isNotEmpty() || host.setEffectGain(0,false,-60).isNotEmpty()
        || host.setEffectGain(0,false,121).isEmpty() || !render()) return 106;
    const auto changedPeaks = host.takeEffectPeaks(0);
    // The IN max includes the initial ramp; inspect the steady-state next pass.
    if (!render() || changedPeaks.out<=0.f ||
        std::abs(host.takeEffectPeaks(0).in-.1f*FxGain::linear(-120))>1.e-4f) return 107;
    if (host.savePreset(126,"Trim").isNotEmpty() || host.preload(126).isNotEmpty()
        || host.recall(126).isNotEmpty() || !render()
        || host.plugins()[0].inputGain!=-120 || host.plugins()[0].outputGain!=-60) return 108;
    if (host.setEffectGain(0,true,0).isNotEmpty() || host.setEffectGain(0,false,0).isNotEmpty()) return 109;
    host.setEffectMeters(false);
    auto targets = host.midiTargets(0);
    auto chosen = std::find_if(targets.begin(),targets.end(),[&](const auto& t) {
        auto* p = hosted(*h.working->nodes[0].plugin,t.id);
        return p && t.name.containsIgnoreCase("Mix");
    });
    if (chosen==targets.end())
        chosen = std::find_if(targets.begin(),targets.end(),[&](const auto& t) {
            auto* p = hosted(*h.working->nodes[0].plugin,t.id);
            return p != nullptr;
        });
    // Run MIDI integration on an automatable parameter when available.
    String tested;
    if (chosen!=targets.end()) {
        tested = chosen->id;
        auto* p = hosted(*h.working->nodes[0].plugin,tested);
        const auto initial = p->getValue();
        if (host.armMidiLearn(0,tested).isNotEmpty() || !host.isMidiLearning(0)) return 40;
        h.handleIncomingMidiMessage(nullptr,MidiMessage::controllerEvent(3,11,127));
        h.timerCallback();
        if (host.isMidiLearning(0) || p->getValue()!=initial || host.midiSummary(0)!="CH 3 / CC 11") return 41;
        h.handleIncomingMidiMessage(nullptr,MidiMessage::controllerEvent(4,11,127));
        h.handleIncomingMidiMessage(nullptr,MidiMessage::controllerEvent(3,12,127));
        h.timerCallback();
        if (p->getValue()!=initial) return 42;
        h.handleIncomingMidiMessage(nullptr,MidiMessage::controllerEvent(3,11,127));
        h.handleIncomingMidiMessage(nullptr,MidiMessage::controllerEvent(3,11,32));
        h.timerCallback();
        if (std::abs(p->getValue()-midiValue(*p,32))>1.e-6f || !render()) return 43;
    } else if (trustedPlugin.getFileName()=="Aurora Ensemble.vst3") return 51;
    if (host.savePreset(0,"Offline").isNotEmpty() || !host.ready(0)) return 23;
    TemporaryFile backup(".xml"), invalid(".xml");
    const auto saved = h.testFile.loadFileAsString();
    const auto& file = backup.getFile();
    if (tested.isNotEmpty() && !saved.contains("cc=\"11\"")) return 52;
    if (host.exportPreset(0,file).isNotEmpty() || file.loadFileAsString()!=saved ||
        host.exportPreset(0,file).isEmpty() || host.importPreset(0,file).isEmpty()) return 29;
    auto* before = h.slots[0];
    if (usingGainFixture) {
        auto xml=parseXML(saved);
        auto* entry=xml ? xml->getFirstChildElement() : nullptr;
        auto* descriptor=entry ? entry->getFirstChildElement() : nullptr;
        if (!descriptor || entry->getStringAttribute("state").isEmpty()) return 174;
        descriptor->setAttribute("uniqueId","4C684732");
        descriptor->setAttribute("uid","4C684732");
        if (!invalid.getFile().replaceWithText(xml->toString())
            || !host.importPreset(0,invalid.getFile(),true).contains("VST2 plug-in ID changed")
            || h.slots[0]!=before || h.testFile.loadFileAsString()!=saved || !render()) return 175;
    }
    if (!invalid.getFile().replaceWithText("<LIVE_PRESET version=\"6\" name=\"bad\"/>") ||
        host.importPreset(0,invalid.getFile(),true).isEmpty() || h.slots[0]!=before ||
        h.testFile.loadFileAsString()!=saved || host.activeSlot()!=0) return 30;
    if (tested.isNotEmpty()) {
        const auto malformed = saved.replace("cc=\"11\"","cc=\"120\"");
        if (malformed==saved || !invalid.getFile().replaceWithText(malformed) ||
            host.importPreset(0,invalid.getFile(),true).isEmpty() || h.slots[0]!=before ||
            h.testFile.loadFileAsString()!=saved) return 58;
    }
    if (host.preload(0).isNotEmpty() || host.presetName(0)!="Offline") return 24;
    if (host.removePlugin(0).isNotEmpty() || !host.plugins().empty() || !render()) return 25;
    if (host.savePreset(0,"Dry").isNotEmpty()) return 31;
    auto* playing = h.current;
    if (host.importPreset(0,file,true).isNotEmpty() || !host.ready(0) ||
        host.activeSlot()!=-1 || host.presetName(0)!="Offline" || h.testFile.loadFileAsString()!=saved ||
        !host.plugins().empty() || !render() || h.current!=playing) return 32;
    h.handleIncomingMidiMessage(nullptr,MidiMessage::programChange(1,0));
    h.timerCallback();
    if (host.activeSlot()!=0 || host.plugins().size()!=1 || !render()) return 26;
    if (tested.isNotEmpty()) {
        auto* p = hosted(*h.working->nodes[0].plugin,tested);
        if (!p || std::abs(p->getValue()-midiValue(*p,32))>1.e-6f) return 44;
        if (usingGainFixture)
            for (int i=0;i<128;++i)
                if (std::abs(left[i]-p->getValue()*in[i])>1.e-6f
                    || std::abs(right[i]-p->getValue()*in[i])>1.e-6f) return 176;
        h.handleIncomingMidiMessage(nullptr,MidiMessage::controllerEvent(3,11,64));
        h.timerCallback();
        if (std::abs(p->getValue()-midiValue(*p,64))>1.e-6f) return 45;
        h.handleIncomingMidiMessage(nullptr,MidiMessage::controllerEvent(3,11,127));
        h.handleIncomingMidiMessage(nullptr,MidiMessage::programChange(1,0));
        h.timerCallback();
        if (std::abs(p->getValue()-midiValue(*p,32))>1.e-6f) return 46;
        h.handleIncomingMidiMessage(nullptr,MidiMessage::programChange(1,0));
        h.handleIncomingMidiMessage(nullptr,MidiMessage::controllerEvent(3,11,127));
        h.timerCallback();
        if (std::abs(p->getValue()-midiValue(*p,127))>1.e-6f) return 84;
        h.handleIncomingMidiMessage(nullptr,MidiMessage::programChange(1,0));
        h.timerCallback();
        if (std::abs(p->getValue()-midiValue(*p,32))>1.e-6f) return 85;
        h.handleIncomingMidiMessage(nullptr,MidiMessage::programChange(1,42));
        h.handleIncomingMidiMessage(nullptr,MidiMessage::controllerEvent(3,11,127));
        h.timerCallback();
        if (std::abs(p->getValue()-midiValue(*p,32))>1.e-6f) return 86;
        if (host.armMidiLearn(0,tested).isNotEmpty()) return 47;
        host.setMuted(true);
        h.handleIncomingMidiMessage(nullptr,MidiMessage::controllerEvent(1,13,127));
        h.timerCallback();
        const auto bindings = host.midiTargets(0);
        if (host.isMidiLearning(0) || std::none_of(bindings.begin(),bindings.end(),[&](const auto& b) {
            return b.id==tested && b.channel==3 && b.cc==11;
        })) return 48;
        if (host.removeMidiBinding(0,tested).isNotEmpty()) return 49;
        host.setMuted(false);
        h.handleIncomingMidiMessage(nullptr,MidiMessage::controllerEvent(3,11,127));
        h.timerCallback();
        if (std::abs(p->getValue()-midiValue(*p,32))>1.e-6f) return 50;
    }
    if (tested.isNotEmpty() && chosen->name.containsIgnoreCase("Mix")) {
        // Native VST3 beginEdit/performEdit forwarding can be tested without
        // moving a physical knob: enter the same public JUCE gesture path.
        if (host.armMidiLearn(0).isNotEmpty() || !h.listened) return 53;
        auto* p = hosted(*h.working->nodes[0].plugin,tested);
        p->beginChangeGesture();
        p->endChangeGesture();
        h.timerCallback();
        if (h.listened || h.learnParameter!=tested) return 54;
        h.handleIncomingMidiMessage(nullptr,MidiMessage::controllerEvent(2,7,127));
        h.timerCallback();
        const auto bindings = host.midiTargets(0);
        if (host.isMidiLearning(0) || std::none_of(bindings.begin(),bindings.end(),[&](const auto& b) {
            return b.id==tested && b.channel==2 && b.cc==7;
        })) return 55;
        auto* editor = h.findEditor(h.working->nodes[0].plugin.get());
        if (!editor || host.armMidiLearn(0).isNotEmpty() || h.findEditor(h.working->nodes[0].plugin.get())!=editor) return 56;
        if (host.midiSummary(0)!="Move VST knob") return 59;
        if (!editor->getContentComponent()->keyPressed(KeyPress(KeyPress::escapeKey)) || !host.muted() || host.isMidiLearning(0)) return 60;
        host.setMuted(false);
        if (host.armMidiLearn(0).isNotEmpty()) return 61;
        editor->closeButtonPressed();
        h.timerCallback();
        if (host.isMidiLearning(0) || h.listened) return 57;
        h.editors.clear();
    }
    if (host.setBypass(0,true).isNotEmpty() || host.pluginLatency()!=0 || !render()) return 27;
    h.timerCallback();
    if (host.recall(0).isNotEmpty() || host.plugins()[0].bypassed || !render()) return 28;
    if (host.addPlugin(trustedPlugin).isNotEmpty() || host.addPlugin(trustedPlugin).isNotEmpty()) return 62;
    using M = LiveEngine::RouteMode;
    if (host.setRouting(1,0,M::left).isNotEmpty() || host.setRouting(2,0,M::right).isNotEmpty()
        || host.setRouting(0,1,M::stereo).isEmpty() || host.movePlugin(0,1).isEmpty()) return 63;
    if (!h.working->parallel || h.working->ends!=std::vector<int>{1,2} || !render()) return 64;
    if (host.savePreset(0,"Parallel").isNotEmpty() || host.preload(0).isNotEmpty()
        || host.recall(0).isNotEmpty() || host.plugins()[2].source!=0 || host.plugins()[2].mode!=M::right
        || !render()) return 65;
    {
        // A faulty parallel return must not expose a partial mix, and must
        // not prevent a healthy preset from taking over.
        if (host.preload(0).isNotEmpty()) return 133;
        h.current->nodes[2].plugin->suspendProcessing(true);
        in.fill(.1f);
        h.audioDeviceIOCallbackWithContext(inputs,1,outputs,2,37,{});
        for (auto* channel : outputs)
            for (int i=0; i<37; ++i)
                if (channel[i]!=0.f) return 134;
        if (!host.activeRenderFailed() || host.recall(0).isNotEmpty()) return 135;
        // Inspect the hand-off itself: another callback would hide stale failure state.
        for (int k=0; k<375 && h.current!=h.working; ++k)
            h.audioDeviceIOCallbackWithContext(inputs,1,outputs,2,128,{});
        if (h.current!=h.working || !host.chainApplied() || host.activeRenderFailed()
            || host.status().contains("Active VST failed")) return 136;
        if (!render()) return 137;
    }
    if (host.openEditor(0).isNotEmpty() || host.openEditor(1).isNotEmpty()
        || host.openEditor(2).isNotEmpty() || h.editors.size()!=3) return 68;
    auto* first = h.findEditor(h.working->nodes[0].plugin.get());
    auto* second = h.findEditor(h.working->nodes[1].plugin.get());
    auto* third = h.findEditor(h.working->nodes[2].plugin.get());
    if (!first || !second || !third || !first->isVisible() || !second->isVisible() || !third->isVisible()) return 69;
    auto& panel = *static_cast<EditorPanel*>(first->getContentComponent());
    auto& otherPanel = *static_cast<EditorPanel*>(second->getContentComponent());
    const bool otherMode = otherPanel.showsSimple();
    panel.switchMode(true);
    if (!panel.showsSimple() || !h.working->nodes[0].effect.simpleEditor
        || otherPanel.showsSimple()!=otherMode || h.editors.size()!=3) return 110;
    if (host.savePreset(126,"Simple UI").isNotEmpty() || host.preload(126).isNotEmpty()
        || !h.slots[126]->nodes[0].effect.simpleEditor) return 111;
    panel.switchMode(false);
    if (first->plugin->hasEditor() && panel.showsSimple()) return 112;
    second->closeButtonPressed();
    if (!first->isVisible() || second->isVisible() || !third->isVisible()) return 70;
    if (host.openEditor(1).isNotEmpty() || h.editors.size()!=3 || !second->isVisible()) return 71;
    if (!third->getContentComponent()->keyPressed(KeyPress(KeyPress::escapeKey)) || !host.muted()) return 72;
    host.setMuted(false);
    if (host.delayCompensation() || host.setDelayCompensation(true).isNotEmpty() || !host.delayCompensation()
        || host.savePreset(0,"PDC").isNotEmpty() || host.preload(0).isNotEmpty() || host.recall(0).isNotEmpty()
        || !host.delayCompensation() || !render() || host.setDelayCompensation(false).isNotEmpty()
        || host.delayCompensation() || !render()) return 87;
    // Verify planning includes the unprocessed channel and both channels of
    // the fast return, even for a short block and an asymmetric graph.
    if (host.setDelayCompensation(true).isNotEmpty()) return 88;
    auto* meterChain = h.working;
    AudioBuffer<float> meterBuffer(2,128);
    meterBuffer.clear();
    meterBuffer.setSample(0,0,-.25f);
    meterBuffer.setSample(1,0,.75f);
    auto checkNode = [&](M mode,bool collect,float expected) {
        Node bypass;
        bypass.effect.bypass = true;
        bypass.effect.mode = mode;
        auto* meter = collect ? &meterChain->meters[0] : nullptr;
        if (!meterChain->renderNode(bypass,meterBuffer,128,meter)) return false;
        const auto measured = host.takeEffectPeaks(0);
        return measured.in==expected && measured.out==expected
            && meterBuffer.getSample(0,0)==-.25f && meterBuffer.getSample(1,0)==.75f;
    };
    if (!checkNode(M::stereo,true,.75f) || !checkNode(M::left,true,.25f)
        || !checkNode(M::right,true,.75f) || !checkNode(M::stereo,false,0.f)) return 96;
    host.setEffectMeters(true);
    if (!render() || !render()) return 97;
    host.setEffectMeters(false);
    if (!render() || host.takeEffectPeaks(0).in!=0.f || host.takeEffectPeaks(0).out!=0.f) return 98;
    const auto oldLatency = host.pluginLatency();
    const auto oldSerial = host.chainSerial();
    if (host.setReturnLevel(0,-60).isEmpty() || host.setReturnLevel(1,-601).isEmpty()
        || host.setReturnLevel(1,-60).isNotEmpty() || host.chainSerial()!=oldSerial
        || host.pluginLatency()!=oldLatency || host.plugins()[1].returnLevel!=-60
        || host.savePreset(0,"PDC and levels").isNotEmpty() || host.preload(0).isNotEmpty()
        || host.recall(0).isNotEmpty() || !host.delayCompensation()
        || host.plugins()[1].returnLevel!=-60 || !render()) return 95;
    auto* plan = h.working;
    plan->nodes[1].plugin->setLatencySamples(128);
    plan->nodes[2].plugin->setLatencySamples(0);
    if (!plan->prepareCompensation(1024) || plan->delayFloats!=384
        || plan->prepareCompensation(383)) return 89;
    plan->nodes[1].plugin->setLatencySamples(129);
    h.timerCallback();
    if (!render() || !host.delayCompensationNeedsRefresh()) return 90;
    if (host.setDelayCompensation(false).isNotEmpty()) return 91;
    if (host.setSend(-1,2,true).isNotEmpty() || host.plugins()[2].source!=-1 || !h.editors.empty() || !render()) return 66;
    if (host.removePlugin(0).isNotEmpty() || host.plugins()[0].source!=-1 || !render()) return 67;
    h.audioDeviceStopped();
    return 0;
}

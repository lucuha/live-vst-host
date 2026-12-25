#pragma once
#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <cstdint>
#include <memory>
#include <vector>

// Control calls are message-thread only. The device manager owns its native
// WASAPI and ASIO backends. Guitar inputs are indexed among enabled channels.
class LiveEngine final {
public:
    enum class RouteMode { stereo, left, right, swap };
    static constexpr int previousEffect = -2, hostInput = -1;
    juce::String setRouting(int effect,int source,RouteMode);
    juce::String setSend(int source,int destination,bool enabled);
    juce::String setReturnLevel(int effect, int tenthsDb);
    juce::String setEffectGain(int effect, bool input, int tenthsDb);
    static constexpr int minReturnLevel = -600, maxReturnLevel = 120;
    struct PluginInfo { juce::String name; bool bypassed{}; int latency{}; int source{previousEffect}; RouteMode mode{RouteMode::stereo}; bool isReturn{}; int returnLevel{}, inputGain{}, outputGain{}; };
    struct MidiTarget { juce::String id, name; int channel, cc; };
    std::vector<MidiTarget> midiTargets(int effect) const;
    juce::String armMidiLearn(int effect,const juce::String& parameterId = {});
    juce::String removeMidiBinding(int effect,const juce::String& parameterId);
    juce::String midiSummary(int effect) const;
    bool isMidiLearning(int effect) const;
    void cancelMidiLearn();
    std::uint64_t chainSerial() const;
    bool isCurrentChain(std::uint64_t) const;
    static int runOfflineTest(const juce::String& benchmarkCsv = {});
    static int runPluginTest(const juce::File& trustedPlugin,const juce::File& secondPlugin = {},double sampleRate = 48000);
    static int runLegacyRejectionTest(const juce::File& effect,const juce::File& instrument);
    LiveEngine();
    ~LiveEngine();
    LiveEngine(const LiveEngine&) = delete;
    LiveEngine& operator=(const LiveEngine&) = delete;
    juce::AudioDeviceManager& deviceManager();
    juce::String start();
    void setMuted(bool);
    bool muted() const;
    bool autoResume() const;
    bool delayCompensation() const;
    bool delayCompensationNeedsRefresh() const;
    juce::String setDelayCompensation(bool);
    juce::String setAutoResume(bool);
    void setInputChannel(int index);
    int inputChannel() const;
    juce::String addPlugin(const juce::File&);
    juce::String movePlugin(int index, int delta);
    juce::String removePlugin(int index);
    juce::String openEditor(int index);
    juce::String setBypass(int index, bool);
    juce::String savePreset(int slot, const juce::String& name);
    juce::String exportPreset(int slot, const juce::File& destination, bool overwrite = false) const;
    juce::String importPreset(int slot, const juce::File& source, bool overwrite = false);
    juce::String preload(int slot);
    bool ready(int slot) const;
    juce::String recall(int slot);
    std::vector<PluginInfo> plugins() const;
    juce::String presetName(int slot) const;
    int activeSlot() const;
    bool chainApplied() const;
    bool activeRenderFailed() const;
    double sampleRate() const;
    int blockSize() const;
    int deviceLatency() const;
    int pluginLatency() const;
    float inputPeak() const;
    float peak() const;
    struct EffectPeaks { float in{}, out{}; };
    void setEffectMeters(bool enabled);
    EffectPeaks takeEffectPeaks(int effect);
    juce::String status() const;
private:
    juce::String detachPresetForEditing();
    struct Impl;
    std::unique_ptr<Impl> impl;
};

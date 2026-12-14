#pragma once
#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include <memory>
#include <vector>

// Control calls are message-thread only. The device manager owns its native
// WASAPI and ASIO backends. Guitar inputs are indexed among enabled channels.
class LiveEngine final {
public:
    struct PluginInfo { juce::String name; bool bypassed{}; int latency{}; };
    static int runOfflineTest();
    static int runPluginTest(const juce::File& trustedPlugin);
    LiveEngine();
    ~LiveEngine();
    LiveEngine(const LiveEngine&) = delete;
    LiveEngine& operator=(const LiveEngine&) = delete;
    juce::AudioDeviceManager& deviceManager();
    juce::String start();
    void setMuted(bool);
    bool muted() const;
    bool autoResume() const;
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
    double sampleRate() const;
    int blockSize() const;
    int deviceLatency() const;
    int pluginLatency() const;
    float inputPeak() const;
    float peak() const;
    juce::String status() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
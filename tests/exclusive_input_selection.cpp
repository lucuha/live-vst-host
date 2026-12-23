#include <juce_audio_utils/juce_audio_utils.h>

// Opt-in integration check: select a named input in the same JUCE settings
// component as Audio + MIDI. Never opens an output, saves a setting, or
// consumes/saves input samples in the application.
namespace
{
juce::ComboBox* findInput (juce::Component& parent, const juce::String& name, int& id)
{
    for (auto* child : parent.getChildren())
    {
        if (auto* box = dynamic_cast<juce::ComboBox*> (child))
            for (int i = 0; i < box->getNumItems(); ++i)
                if (box->getItemText (i) == name)
                {
                    id = box->getItemId (i);
                    return box;
                }

        if (auto* box = findInput (*child, name, id))
            return box;
    }
    return nullptr;
}
}

int runExclusiveInputSelectionCheck (const juce::String& input, int rate, int frames)
{
    if (input.isEmpty()) return 30;
    juce::AudioDeviceManager manager;
    juce::XmlElement empty ("DEVICESETUP");
    const juce::String exclusive ("Windows Audio (Exclusive Mode)");
    empty.setAttribute ("deviceType", exclusive);
    if (rate > 0) empty.setAttribute ("audioDeviceRate", rate);
    if (frames > 0) empty.setAttribute ("audioDeviceBufferSize", frames);
    if (manager.initialise (1, 2, &empty, false).isNotEmpty()
        || manager.getCurrentAudioDeviceType() != exclusive
        || manager.getCurrentAudioDevice() != nullptr)
        return 31;

    juce::AudioDeviceSelectorComponent selector (manager, 1, 64, 1, 2, true, false, false, false);
    int id = 0;
    auto* box = findInput (selector, input, id);
    if (box == nullptr) return 32;
    // Empty setup does not retain rate/buffer. Apply these options on the
    // new device after exercising the actual input dropdown callback.
    box->setSelectedId (id, juce::sendNotificationSync);
    auto setup = manager.getAudioDeviceSetup();
    if (manager.getCurrentAudioDevice() == nullptr) return 33;
    if (rate > 0 || frames > 0)
    {
        if (rate > 0) setup.sampleRate = rate;
        if (frames > 0) setup.bufferSize = frames;
        if (manager.setAudioDeviceSetup (setup, false).isNotEmpty()) return 34;
        setup = manager.getAudioDeviceSetup();
    }
    auto* dev = manager.getCurrentAudioDevice();
    return dev != nullptr && dev->isOpen() && dev->getTypeName() == exclusive
            && setup.inputDeviceName == input && setup.outputDeviceName.isEmpty()
            && (rate == 0 || dev->getCurrentSampleRate() == rate)
            && (frames == 0 || dev->getCurrentBufferSizeSamples() == frames)
            && setup.inputChannels.countNumberOfSetBits() == 1
            && dev->getActiveInputChannels().countNumberOfSetBits() == 1 ? 0 : 33;
}

// Use the same JUCE converter, interleaving and source offset as WASAPI's
// copyBuffersFromReservoir. Opposite values and a unique value per frame make
// channel bleed, a swapped lane, or an incorrect physical stride observable.
int runExclusiveCaptureStrideCheck()
{
    using namespace juce;
    using D = AudioData::Pointer<AudioData::Float32, AudioData::NativeEndian, AudioData::NonInterleaved, AudioData::NonConst>;
    using S = AudioData::Pointer<AudioData::Int24, AudioData::LittleEndian, AudioData::Interleaved, AudioData::Const>;
    constexpr int frames = 11;
    uint8 pcm[frames * 2 * 3] {};
    for (int n = 0; n < frames; ++n)
        for (int ch = 0; ch < 2; ++ch)
        {
            const auto x = static_cast<uint32> ((n + 1) * (ch == 0 ? 65536 : -32768));
            for (int b = 0; b < 3; ++b)
                pcm[(n * 2 + ch) * 3 + b] = static_cast<uint8> (x >> (8 * b));
        }

    AudioData::ConverterInstance<S, D> convert (2, 1);
    for (int ch = 0; ch < 2; ++ch)
    {
        float out[frames] {};
        convert.convertSamples (out, 0, pcm, ch, frames);
        for (int n = 0; n < frames; ++n)
            if (out[n] != float ((n + 1) * (ch == 0 ? 65536 : -32768)) / 8388608.0f)
                return 35;
    }
    return 0;
}

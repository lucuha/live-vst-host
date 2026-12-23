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

int runExclusiveInputSelectionCheck (const juce::String& input)
{
    if (input.isEmpty()) return 30;
    juce::AudioDeviceManager manager;
    juce::XmlElement empty ("DEVICESETUP");
    const juce::String exclusive ("Windows Audio (Exclusive Mode)");
    empty.setAttribute ("deviceType", exclusive);
    if (manager.initialise (1, 2, &empty, false).isNotEmpty()
        || manager.getCurrentAudioDeviceType() != exclusive
        || manager.getCurrentAudioDevice() != nullptr)
        return 31;

    juce::AudioDeviceSelectorComponent selector (manager, 1, 64, 1, 2, true, false, false, false);
    int id = 0;
    auto* box = findInput (selector, input, id);
    if (box == nullptr) return 32;
    box->setSelectedId (id, juce::sendNotificationSync);
    auto* dev = manager.getCurrentAudioDevice();
    auto setup = manager.getAudioDeviceSetup();
    return dev != nullptr && dev->isOpen() && dev->getTypeName() == exclusive
            && setup.inputDeviceName == input && setup.outputDeviceName.isEmpty()
            && setup.inputChannels.countNumberOfSetBits() == 1
            && dev->getActiveInputChannels().countNumberOfSetBits() == 1 ? 0 : 33;
}

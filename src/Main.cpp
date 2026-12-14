#include "MainComponent.h"
#include "Engine.h"

#ifndef JUCE_APPLICATION_VERSION_STRING
 #define JUCE_APPLICATION_VERSION_STRING "0.1.0"
#endif

namespace
{
class StageWindow final : public juce::DocumentWindow
{
public:
    StageWindow() : DocumentWindow ("Live VST Host", juce::Colour (0xff101516), allButtons)
    {
        setUsingNativeTitleBar (true);
        setContentOwned (makeLivePanel().release(), true);
        setResizable (true, false);
        setResizeLimits (890, 600, 4096, 2160);
        centreWithSize (getWidth(), getHeight());
        setVisible (true);
    }

    void closeButtonPressed() override
    {
        juce::JUCEApplication::getInstance()->systemRequestedQuit();
    }
};

class LiveApp final : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override { return "Live VST Host"; }
    const juce::String getApplicationVersion() override { return JUCE_APPLICATION_VERSION_STRING; }
    bool moreThanOneInstanceAllowed() override { return false; }
    void initialise (const juce::String& args) override
    {
        if (args.trim() == "--ui-smoke-test")
        {
            setApplicationReturnValue (runUiSmokeTest());
            quit();
            return;
        }
        if (args.trim() == "--engine-smoke-test")
        {
            setApplicationReturnValue (LiveEngine::runOfflineTest());
            quit();
            return;
        }
        if (args.startsWith ("--plugin-smoke-test "))
        {
            const auto path = args.fromFirstOccurrenceOf (" ", false, false).trim().unquoted();
            setApplicationReturnValue (juce::File::isAbsolutePath (path)
                                       ? LiveEngine::runPluginTest (juce::File (path)) : 20);
            quit();
            return;
        }
        window = std::make_unique<StageWindow>();
    }

    void shutdown() override { window.reset(); }
private:
    std::unique_ptr<StageWindow> window;
};
}

START_JUCE_APPLICATION (LiveApp)

#include "MainComponent.h"
#include "Engine.h"

#ifndef JUCE_APPLICATION_VERSION_STRING
 #define JUCE_APPLICATION_VERSION_STRING "0.1.0"
#endif

#if LIVEHOST_EXCLUSIVE_INPUT_CHECK
int runExclusiveInputSelectionCheck (const juce::String&, int rate, int frames);
int runExclusiveCaptureStrideCheck();
#endif

namespace
{
constexpr auto productName = "Live Guitar Host";
class StageWindow final : public juce::DocumentWindow
{
public:
    StageWindow() : DocumentWindow (productName, juce::Colour (0xff101516), allButtons)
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
    const juce::String getApplicationName() override { return productName; }
    const juce::String getApplicationVersion() override { return JUCE_APPLICATION_VERSION_STRING; }
    bool moreThanOneInstanceAllowed() override
    {
        // An already-running stage instance must never swallow a CTest command.
        const auto args = getCommandLineParameters().trim();
       #if LIVEHOST_EXCLUSIVE_INPUT_CHECK
        if (args.startsWith ("--exclusive-input-check ") || args == "--exclusive-stride-check") return true;
       #endif
        return args.startsWith("--offline-render-benchmark ") || args == "--ui-smoke-test" || args == "--engine-smoke-test"
            || args.startsWith("--plugin-smoke-test ") || args.startsWith("--mixed-plugin-test ")
            || args.startsWith("--legacy-rejection-test ");
    }
    void initialise (const juce::String& args) override
    {
       #if LIVEHOST_EXCLUSIVE_INPUT_CHECK
        if (args == "--exclusive-stride-check")
        {
            setApplicationReturnValue (runExclusiveCaptureStrideCheck());
            quit();
            return;
        }
        if (args.startsWith ("--exclusive-input-check "))
        {
            const auto params = getCommandLineParameterArray();
            setApplicationReturnValue ((params.size() == 2 || params.size() == 4)
                ? runExclusiveInputSelectionCheck (params[1], params.size() == 4 ? params[2].getIntValue() : 0, params.size() == 4 ? params[3].getIntValue() : 0) : 30);
            quit();
            return;
        }
       #endif
        if (args.trim() == "--ui-smoke-test")
        {
            setApplicationReturnValue (runUiSmokeTest());
            quit();
            return;
        }
        if (args.startsWith("--offline-render-benchmark "))
        {
            const auto params = getCommandLineParameterArray();
            setApplicationReturnValue(params.size()==2 ? LiveEngine::runOfflineTest(params[1]) : 207);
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
            const auto files=getCommandLineParameterArray();
            const auto rate=files.size()==3 ? files[2].getIntValue() : 48000;
            setApplicationReturnValue((files.size()==2 || files.size()==3) && juce::File::isAbsolutePath(files[1])
                && (rate==44100 || rate==48000 || rate==96000)
                ? LiveEngine::runPluginTest(juce::File(files[1]),{},rate) : 20);
            quit();
            return;
        }
        if (args.startsWith("--mixed-plugin-test "))
        {
            auto files=getCommandLineParameterArray();
            setApplicationReturnValue(files.size()==3 && juce::File::isAbsolutePath(files[1])
                && juce::File::isAbsolutePath(files[2])
                ? LiveEngine::runPluginTest(juce::File(files[1]),juce::File(files[2])) : 20);
            quit();
            return;
        }
        if (args.startsWith("--legacy-rejection-test "))
        {
            const auto files=getCommandLineParameterArray();
            setApplicationReturnValue(files.size()==3 && juce::File::isAbsolutePath(files[1])
                && juce::File::isAbsolutePath(files[2])
                ? LiveEngine::runLegacyRejectionTest(juce::File(files[1]),juce::File(files[2])) : 20);
            quit();
            return;
        }
        // Prior releases use this JUCE lock name. The public title can change,
        // but both versions still write the same preset and device files.
        if (!legacySettingsLock.enter (0))
        {
            setApplicationReturnValue (1);
            const auto dialog = juce::MessageBoxOptions()
                .withIconType (juce::MessageBoxIconType::WarningIcon)
                .withTitle (productName)
                .withMessage ("Close the previous host before opening Live Guitar Host.")
                .withButton ("OK");
            juce::NativeMessageBox::showAsync (dialog, [this] (int) { quit(); });
            return;
        }
        window = std::make_unique<StageWindow>();
    }

    void shutdown() override { window.reset(); }
private:
    juce::InterProcessLock legacySettingsLock { "juceAppLock_Live VST Host" };
    std::unique_ptr<StageWindow> window;
};
}

START_JUCE_APPLICATION (LiveApp)

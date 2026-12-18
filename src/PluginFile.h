#pragma once
#include <juce_core/juce_core.h>

namespace hostfile {
inline juce::String formatForPath(const juce::String& path) {
    if (path.endsWithIgnoreCase(".vst3")) return "VST3";
   #if JUCE_WINDOWS
    if (path.endsWithIgnoreCase(".dll")) return "VST";
   #endif
    return {};
}

// Read the PE export directory without loading code (even DllMain). Ordinary
// DLLs are not plug-ins. A bare "main" export has no reliable VST signature.
juce::String checkLegacyDll(const juce::File&);
}

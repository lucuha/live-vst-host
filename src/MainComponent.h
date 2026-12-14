#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include <memory>

std::unique_ptr<juce::Component> makeLivePanel();
int runUiSmokeTest();

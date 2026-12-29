#include "MainComponent.h"
#include "Engine.h"
#include "PluginFile.h"
#include <juce_audio_utils/juce_audio_utils.h>
#include <array>
#include <cmath>

namespace
{
using namespace juce;

const Colour ink (0xff101516), surface (0xff1b2325), key (0xff2b393c),
             paper (0xffedf4f2), dim (0xffb4c4c4), mint (0xff72e5be),
             amber (0xffffc776), red (0xffff746c);

String pc (int slot) { return "PC " + String (slot).paddedLeft ('0', 3); }

String estimate (int device, int fx, double hz)
{
    if (hz <= 0 || device < 0 || fx < 0) return "Latency unavailable";
    return "Est. " + String (1000.0 * (double (device) + fx) / hz, 2) + " ms   /   I/O "
         + String (device) + " + FX " + String (fx) + " samples";
}

void style (TextButton& b, Colour bg, Colour fg)
{
    b.setColour (TextButton::buttonColourId, bg);
    b.setColour (TextButton::textColourOffId, fg);
}

void label (Component& parent, Label& l, float size, Colour colour)
{
    parent.addAndMakeVisible (l);
    l.setFont (FontOptions (size, Font::bold));
    l.setColour (Label::textColourId, colour);
    l.setJustificationType (Justification::centredLeft);
}

struct Meter final : Component
{
    explicit Meter (String text) : title (std::move (text)) {}
    void update (float peak)
    {
        level = jmax (level * 0.85f, std::isfinite (peak) ? peak : 0.0f);
        clip = peak >= 1.0f || ! std::isfinite (peak) ? 35 : jmax (0, clip - 1);
        repaint();
    }
    void reset() { if (level!=0.f || clip!=0) { level = 0.f; clip = 0; repaint(); } }
    void paint (Graphics& g) override
    {
        auto r = getLocalBounds();
        g.setFont (FontOptions (13.0f, Font::bold));
        g.setColour (dim);
        g.drawText (title, r.removeFromLeft (36), Justification::centredLeft);
        g.setColour (clip > 0 ? red : key);
        g.drawText ("CLIP", r.removeFromRight (39), Justification::centredRight);
        auto bar = r.withSizeKeepingCentre (r.getWidth(), 8).toFloat();
        g.setColour (key);
        g.fillRoundedRectangle (bar, 3);
        const float db = Decibels::gainToDecibels (level, -60.0f);
        g.setColour (db >= 0 ? red : db >= -6 ? amber : mint);
        g.fillRoundedRectangle (bar.removeFromLeft (bar.getWidth() * jlimit (0.0f, 1.0f, 1.0f + db / 60.0f)), 3);
    }
    String title;
    float level = 0.0f;
    int clip = 0;
};

struct FxRow final : Component
{
    FxRow()
    {
        label (*this, title, 17, paper);
        label (*this, delay, 13, dim);
        label (*this, midiState, 13, mint);
        for (auto* b : { &toggle, &edit, &midi, &route, &up, &down, &remove })
            addAndMakeVisible (*b);
        style (remove, key, red);
        addAndMakeVisible (inputGain);
        addAndMakeVisible (outputGain);
        addChildComponent (inputLevel);
        addChildComponent (outputLevel);
    }
    void setMeters (bool show)
    {
        if (show==inputLevel.isVisible()) return;
        inputLevel.setVisible (show);
        outputLevel.setVisible (show);
        inputLevel.reset();
        outputLevel.reset();
        resized();
    }
    void resized() override
    {
        auto line = getLocalBounds().reduced (8, 6);
        auto controls = line.removeFromBottom (29);
        toggle.setBounds (controls.removeFromLeft (74).reduced (2));
        remove.setBounds (controls.removeFromRight (68).reduced (2));
        down.setBounds (controls.removeFromRight (56).reduced (2));
        up.setBounds (controls.removeFromRight (44).reduced (2));
        route.setBounds (controls.removeFromRight (56).reduced (2));
        midi.setBounds (controls.removeFromRight (58).reduced (2));
        edit.setBounds (controls.removeFromRight (60).reduced (2));
        title.setBounds (line.removeFromTop (23));
        delay.setBounds (line.removeFromTop (19));
        auto gains = line.removeFromBottom (26);
        inputGain.setBounds (gains.removeFromLeft (gains.getWidth()/2).reduced (2,1));
        outputGain.setBounds (gains.reduced (2,1));
        if (inputLevel.isVisible())
        {
            auto meterLine = line.removeFromBottom (22);
            inputLevel.setBounds (meterLine.removeFromLeft (meterLine.getWidth()/2).withTrimmedRight (8));
            outputLevel.setBounds (meterLine.withTrimmedLeft (8));
        }
        midiState.setBounds (line);
    }
    void paint (Graphics& g) override
    {
        g.setColour (surface);
        g.fillRoundedRectangle (getLocalBounds().reduced (0, 2).toFloat(), 8);
    }
    Label title, delay, midiState;
    Meter inputLevel { "IN" }, outputLevel { "OUT" };
    TextButton inputGain { "IN 0.0 dB" }, outputGain { "OUT 0.0 dB" };
    TextButton toggle, edit { "Edit" }, midi { "MIDI" }, route { "Route" }, up { "Up" }, down { "Down" }, remove { "Remove" };
};

class SignalMap final : public Component
{
    struct Node
    {
        int index, parent, depth;
        String title, mode, destination;
        bool bypass;
        bool operator== (const Node&) const = default;
    };
    std::vector<Node> nodes;
    static constexpr int heightPerNode = 42;

    int pressed = -1;
    bool dragging = false;
    Point<int> cursor;
    static constexpr int header = 28;

    Point<int> port (int row) const
    {
        const int step = jlimit (9, 24, (getWidth() - 390) / 16);
        return { 10 + step * nodes[(size_t) row].depth, header + row * heightPerNode + heightPerNode / 2 };
    }

    int rowAt (Point<int> p) const
    {
        if (!getLocalBounds().contains (p) || p.y < header) return -1;
        // JUCE continues delivering captured mouse events outside the viewport.
        if (auto* view = findParentComponentOfClass<Viewport>(); view && !view->getViewArea().contains (p))
            return -1;
        const int row = (p.y - header) / heightPerNode;
        return row < (int) nodes.size() && p.x >= port (row).x - 4 ? row : -1;
    }

    // A shared vertical segment leads to the next branch arrow below the pointer.
    int wireAt (Point<int> p) const
    {
        for (int i = 1; i < (int) nodes.size(); ++i)
        {
            const auto a = port (nodes[(size_t) i].parent), b = port (i);
            if ((std::abs (p.x - a.x) <= 4 && p.y > a.y + 4 && p.y <= b.y)
                || (std::abs (p.y - b.y) <= 5 && p.x >= a.x && p.x <= b.x + 5))
                return i;
        }
        return -1;
    }

    bool canSend (int from, int to) const
    {
        return from >= 0 && to > 0 && nodes[(size_t) from].index < nodes[(size_t) to].index
            && nodes[(size_t) to].parent != from;
    }

public:
    std::function<void(int, int)> connect;
    std::function<void(int)> openMenu;

    void cancelGesture()
    {
        if (dragging) beginDragAutoRepeat (0);
        pressed = -1;
        dragging = false;
        repaint();
    }

    void mouseDown (const MouseEvent& e) override
    {
        cancelGesture();
        if (e.mods.isPopupMenu())
        {
            int row = wireAt (e.getPosition());
            if (row < 0) row = rowAt (e.getPosition());
            if (row >= 0) openMenu (nodes[(size_t) row].index);
        }
        else if (e.mods.isLeftButtonDown())
            pressed = rowAt (e.getPosition());
    }

    void mouseDrag (const MouseEvent& e) override
    {
        if (pressed < 0 || (!dragging && !e.mouseWasDraggedSinceMouseDown())) return;
        if (!dragging) beginDragAutoRepeat (40);
        dragging = true;
        if (auto* view = findParentComponentOfClass<Viewport>())
        {
            const auto p = e.getEventRelativeTo (view).getPosition();
            view->autoScroll (p.x, p.y, 24, 12);
        }
        cursor = getLocalPoint (nullptr, e.getScreenPosition());
        repaint();
    }

    void mouseUp (const MouseEvent& e) override
    {
        finishGesture (e.getPosition(), dragging || e.mouseWasDraggedSinceMouseDown());
    }

private:
    void finishGesture (Point<int> p, bool drag)
    {
        const int from = pressed, to = rowAt (p);
        cancelGesture();
        if (from < 0) return;
        if (drag && canSend (from, to))
            connect (nodes[(size_t) from].index, nodes[(size_t) to].index);
        else if (!drag && from == to)
            openMenu (nodes[(size_t) from].index);
    }

public:
    static bool smokeCheck()
    {
        SignalMap map;
        std::vector<LiveEngine::PluginInfo> fx (4);
        fx[2].source = 0;
        fx[3].source = 1;
        map.update (fx); // Display order is INPUT, #1, #2, #4, #3.
        map.setSize (540, map.contentHeight());
        const auto arrow = Point<int> (map.port (2).x, map.port (3).y - 12);
        if (map.wireAt (arrow) != 3 || map.wireAt (map.port (4)) != 4) return false;
        int calls = 0;
        map.connect = [&] (int source, int target)
        {
            calls += source == 2 && target == 3 ? 1 : 100;
        };
        map.pressed = 4;
        map.finishGesture (map.port (3), true);
        // Reverse, duplicate, self and outside drops must leave the graph alone.
        for (int source : { 3, 2, 4 })
        {
            map.pressed = source;
            map.finishGesture (map.port (source == 2 ? 3 : 4), true);
        }
        map.pressed = 0;
        map.finishGesture ({ -1, -1 }, true);
        if (calls != 1 || !map.canSend (0, 3) || map.canSend (0, 1)) return false;

        Viewport view;
        view.setSize (580, 130);
        view.setViewedComponent (&map, false);
        map.pressed = 0;
        map.finishGesture (map.port (4), true);
        if (calls != 1 || map.rowAt (map.port (1)) != 1) return false;
        view.setViewPosition (0, map.getHeight());
        if (map.rowAt (map.port (4)) != 4 || map.rowAt (map.port (0)) != -1) return false;

        // A preset replacement must invalidate the in-flight gesture.
        map.pressed = 0;
        map.dragging = true;
        map.cancelGesture();
        map.finishGesture (map.port (4), true);
        return calls == 1 && !map.dragging;
    }

    int contentHeight() const { return header + (int) nodes.size() * heightPerNode; }

    void update (const std::vector<LiveEngine::PluginInfo>& fx)
    {
        // Children are indexed by source + 1, with host input at zero.
        std::vector<std::vector<int>> children (fx.size() + 1);
        for (int i = 0; i < (int) fx.size(); ++i)
        {
            const int source = fx[(size_t) i].source;
            children[(size_t) (source == LiveEngine::previousEffect ? i : source + 1)].push_back (i);
        }

        std::vector<Node> next;
        const auto visit = [&] (auto& self, int index, int parent, int depth) -> void
        {
            const auto& sends = children[(size_t) (index + 1)];
            const int row = (int) next.size();
            Node node { index, parent, depth, "INPUT", {}, {}, false };
            if (index >= 0)
            {
                const auto& effect = fx[(size_t) index];
                const char* modes[] = { "Stereo", "L only", "R only", "Swap L/R" };
                const int source = effect.source == LiveEngine::previousEffect ? index - 1 : effect.source;
                const String from = source < 0 ? String ("IN") : "#" + String (source + 1);
                node.title = from + "  >  #" + String (index + 1) + "   " + effect.name;
                node.bypass = effect.bypassed;
                node.mode = node.bypass ? "Bypass" : modes[(int) effect.mode];
                if (effect.isReturn)
                    node.destination = String (effect.returnLevel * 0.1, 1) + " dB  >  MIX  >  OUT";
            }
            if (sends.empty() && node.destination.isEmpty()) node.destination = ">  OUTPUT";
            next.push_back (node);
            // Keep the last child on the trunk so serial chains stay aligned.
            for (int child : sends)
                self (self, child, row, depth + (child != sends.back() ? 1 : 0));
        };
        visit (visit, -1, -1, 0);
        if (next != nodes)
        {
            nodes = std::move (next);
            cancelGesture();
        }
    }

    void paint (Graphics& g) override
    {
        g.setFont (14.0f);
        g.setColour (dim);
        g.drawText ("Drag to connect   /   Click to edit   /   Right-click a wire to disconnect",
                    10, 0, getWidth() - 12, header, Justification::centredLeft);
        g.setFont (15.0f);
        const int target = dragging ? rowAt (cursor) : -1;
        for (int i = 0; i < (int) nodes.size(); ++i)
        {
            const auto& node = nodes[(size_t) i];
            const int x = port (i).x, y = port (i).y;
            g.setColour (mint);
            if (node.parent >= 0)
            {
                const int px = port (node.parent).x;
                const int py = port (node.parent).y;
                g.fillRect (px - 1, py, 2, y - py);
                g.fillRect (px, y - 1, x - px, 2);
                g.fillPath (arrowAt (px, y - 9));
            }
            g.fillEllipse ((float) x - 4, (float) y - 4, 8.f, 8.f);
            auto line = Rectangle<int> (x + 10, y - 18, getWidth() - x - 14, 36);
            g.setColour (surface);
            g.fillRoundedRectangle (line.toFloat(), 6);
            if (dragging && (i == pressed || i == target || canSend (pressed, i)))
            {
                const bool valid = canSend (pressed, i);
                g.setColour (i == pressed ? amber : i == target ? (valid ? mint : red) : mint.withAlpha (0.4f));
                g.drawRoundedRectangle (line.toFloat(), 6, i == target ? 2.5f : 1.f);
            }
            line.reduce (8, 0);
            g.setColour (amber);
            if (node.destination.isNotEmpty())
                g.drawText (node.destination, line.removeFromRight (node.destination.contains ("MIX") ? 164 : 88),
                            Justification::centredRight);
            g.setColour (node.bypass ? dim : mint);
            g.drawText (node.mode, line.removeFromRight (80), Justification::centredRight);
            g.setColour (node.bypass ? dim : paper);
            g.drawText (node.title, line, Justification::centredLeft);
        }
        if (dragging)
        {
            g.setColour (canSend (pressed, target) ? mint : amber);
            g.drawArrow (Line<float> (port (pressed).toFloat(), cursor.toFloat()), 2, 9, 10);
        }
    }

private:
    static Path arrowAt (float x, float y)
    {
        Path p;
        p.addTriangle (x - 4, y - 5, x + 4, y - 5, x, y);
        return p;
    }
};

class LivePanel final : public Component, public FileDragAndDropTarget, private Timer
{
public:
    LivePanel()
    {
        theme.setColour (TextButton::buttonColourId, key);
        theme.setColour (TextButton::textColourOffId, paper);
        theme.setColour (TextEditor::backgroundColourId, surface);
        theme.setColour (TextEditor::focusedOutlineColourId, mint);
        theme.setColour (ComboBox::backgroundColourId, surface);
        setLookAndFeel (&theme);
        setOpaque (true);
        addAndMakeVisible (board);
        label (board, current, 26, paper);
        label (board, device, 15, dim);
        label (board, transport, 14, paper);
        label (board, bankTitle, 16, mint);
        board.addAndMakeVisible (mapButton);
        label (board, latency, 15, paper);
        label (board, statusLine, 15, dim);
        label (board, empty, 21, dim);
        label (board, slotTitle, 14, dim);
        empty.setJustificationType (Justification::centred);
        empty.setText ("Drop a .vst3 or x64 VST2 .dll here", dontSendNotification);
        signalMap.setViewportIgnoreDragFlag (true);
        signalMap.connect = [this] (int from, int to)
        {
            if (rackIsCurrent())
                report (engine.setSend (from, to, true), "Routing changed. Save to keep it.");
        };
        signalMap.openMenu = [this] (int index)
        {
            if (rackIsCurrent()) routingMenu (index, signalMap);
        };
        mapButton.onClick = [this]
        {
            signalMap.cancelGesture();
            const bool show = viewport.getViewedComponent() == &rack;
            mapButton.setButtonText (show ? "FX rack" : "Signal map");
            viewport.setViewedComponent (show ? static_cast<Component*> (&signalMap) : &rack, false);
            refreshChain();
        };
        for (auto* b : { &previous, &next, &add, &settings, &mute, &save, &load, &prepare, &inputSend })
            board.addAndMakeVisible (*b);
        board.addAndMakeVisible (viewport);
        board.addAndMakeVisible (input);
        board.addAndMakeVisible (inMeter);
        board.addAndMakeVisible (outMeter);
        board.addAndMakeVisible (preset);
        board.addAndMakeVisible (showLatency);
        board.addAndMakeVisible (showFxMeters);
        showFxMeters.setTitle ("Show input and output peak meters for each effect");
        showFxMeters.setToggleState (true, dontSendNotification);
        engine.setEffectMeters (true);
        showFxMeters.onClick = [this] {
            engine.setEffectMeters (showFxMeters.getToggleState());
            refreshChain();
        };
        board.addAndMakeVisible (pdc);
        board.addAndMakeVisible (licence);
        licence.setTitle ("Software license and corresponding source");
        licence.onClick = [] {
            const auto version = JUCEApplication::getInstance()->getApplicationVersion();
            const auto dialog = MessageBoxOptions()
                .withIconType (MessageBoxIconType::InfoIcon)
                .withTitle ("Live Guitar Host " + version)
                .withMessage ("Copyright (C) 2026 lucuha. No warranty.\n"
                              "Host code: GNU Affero General Public License v3.\n"
                              "See LICENSE and NOTICE.md for license terms and third-party notices.\n"
                              "VST and ASIO are trademarks of Steinberg Media Technologies GmbH.")
                .withButton ("OK")
                .withButton ("Source and licenses");
            NativeMessageBox::showAsync (dialog, [version] (int result) {
                if (result==1)
                    URL ("https://github.com/lucuha/live-vst-host/releases/tag/v" + version).launchInDefaultBrowser();
            });
        };
        pdc.setTitle ("Align parallel paths using latency reported by VSTs");
        pdc.onClick = [this] {
            if (!engine.delayCompensationNeedsRefresh()) { changePdc (!engine.delayCompensation()); return; }
            PopupMenu menu;
            menu.addItem (1, "Refresh PDC");
            menu.addItem (2, "Turn PDC off");
            const auto serial = engine.chainSerial();
            menu.showMenuAsync (PopupMenu::Options().withTargetComponent (&pdc),
                [safe = SafePointer<LivePanel> (this),serial] (int id) {
                    if (safe && id!=0 && safe->engine.isCurrentChain(serial)) safe->changePdc (id==1);
                });
        };
        board.addAndMakeVisible (autoResume);
        autoResume.onClick = [this] {
            const auto error = engine.setAutoResume (autoResume.getToggleState());
            autoResume.setToggleState (engine.autoResume(), dontSendNotification);
            report (error, engine.autoResume() ? "Auto-resume: same device and channels only, even after long outages. Esc cancels."
                                               : "Device interruption: enable output manually.");
        };
        board.addAndMakeVisible (instant);
        viewport.setViewedComponent (&rack, false);
        viewport.setScrollBarsShown (true, false);
        style (add, mint, ink);
        style (save, mint, ink);
        preset.setInputRestrictions (48);
        // Let Esc bubble up to the panel's emergency mute even while naming a slot.
        preset.setEscapeAndReturnKeysConsumed (false);
        preset.setTitle ("Name of preset to save");
        preset.setTextToShowWhenEmpty ("Preset name", dim);
        input.setTitle ("Guitar input channel");
        input.setTextWhenNothingSelected ("No active input");
        input.onChange = [this] { if (input.getSelectedId() > 0) engine.setInputChannel (input.getSelectedId() - 1); };
        showLatency.setToggleState (true, dontSendNotification);
        showLatency.onClick = [this] { latency.setVisible (showLatency.getToggleState()); };
        previous.setTitle ("Previous preset bank");
        next.setTitle ("Next preset bank");
        previous.onClick = [this] { select (selected - 8); };
        next.onClick = [this] { select (selected + 8); };
        for (int i = 0; i < 8; ++i)
        {
            auto& slot = slots[(size_t) i];
            board.addAndMakeVisible (slot);
            slot.onClick = [this, i]
            {
                select (selected / 8 * 8 + i);
                if (instant.getToggleState()) recallReady (selected);
            };
        }
        board.addAndMakeVisible (importButton);
        board.addAndMakeVisible (exportButton);
        importButton.onClick = [this] { transferPreset (true); };
        exportButton.onClick = [this] { transferPreset (false); };
        save.onClick = [this] { saveSelected(); };
        load.onClick = [this] { recall(); };
        prepare.onClick = [this]
        {
            if (report (engine.preload (selected), pc (selected) + " ready for MIDI."))
                refreshBank();
        };
        settings.setTitle ("Audio and MIDI setup. Opening it mutes the output.");
        settings.onClick = [this] { openSettings(); };
        mute.onClick = [this] { toggleMute(); };
        inputSend.onClick = [this] { routingMenu (-1, inputSend); };
        add.onClick = [this] { browse(); };
        select (0);
        refreshChain();
        updateMute();
        setSize (1040, 680);
        setWantsKeyboardFocus (true);
    }

    ~LivePanel() override
    {
        stopTimer();
        engine.setMuted (true);
        dialog.deleteAndZero();
        viewport.setViewedComponent (nullptr, false);
        setLookAndFeel (nullptr);
    }

    bool smokeCheck()
    {
        if (!SignalMap::smokeCheck()) return false;
        mapButton.onClick();
        if (viewport.getViewedComponent() != &signalMap || empty.isVisible() || signalMap.getHeight() <= 0) return false;
        mapButton.onClick();
        if (viewport.getViewedComponent() != &rack) return false;
        if (! engine.muted() || previous.isEnabled() || ! next.isEnabled()) return false;
        if (autoResume.getToggleState() || engine.autoResume()) return false;
        autoResume.setToggleState (true, dontSendNotification);
        autoResume.onClick();
        if (! engine.autoResume() || ! engine.muted()) return false;
        autoResume.setToggleState (false, dontSendNotification);
        autoResume.onClick();
        if (engine.autoResume()) return false;
        next.onClick();
        if (selected != 8 || ! previous.isEnabled()) return false;
        select (127);
        if (next.isEnabled() || ! slots.back().getButtonText().contains ("PC 127")) return false;
        select (0);
        if (preset.keyPressed (KeyPress (KeyPress::escapeKey))
            || ! keyPressed (KeyPress (KeyPress::escapeKey))) return false;

        // Simulate a device poll between a click and its queued onChange.
        const StringArray channels { "IN 1", "IN 2" };
        syncInput (channels);
        input.setSelectedId (2, sendNotificationAsync);
        syncInput (channels);
        if (input.getSelectedId() != 2) return false;
        input.onChange();
        if (engine.inputChannel() != 1) return false;
        syncInput ({ "IN 1" });
        if (engine.inputChannel() != 0 || input.getSelectedId() != 1) return false;
        syncInput ({});
        if (input.getSelectedId() != 0) return false;
        if (! keyPressed (KeyPress ('2', ModifierKeys::noModifiers, '2'))
            || ! message.startsWith ("PC 001:")) return false;
        instant.setToggleState (true, dontSendNotification);
        slots[3].onClick();
        if (selected!=3 || !message.contains ("Audio unchanged.")) return false;
        instant.setToggleState (false, dontSendNotification);
        bankReady[1] = true;
        if (! bankNeedsRefresh()) return false;
        refreshBank();
        if (bankNeedsRefresh()) return false;
        dialog = new DialogWindow ("Test settings", surface, true, false);
        dialog->setVisible (true);
        updateMute();
        if (!settingsOpen() || mute.isEnabled()) return false;
        toggleMute();
        if (!engine.muted()) return false;
        dialog->setVisible (false);
        updateMute();
        const auto ok = !settingsOpen() && mute.isEnabled();
        dialog.deleteAndZero();
        return ok;
    }

    void start()
    {
        report (engine.start(), "Start with low monitor volume. Choose Audio + MIDI, then unmute.");
        autoResume.setToggleState (engine.autoResume(), dontSendNotification);
        timerCallback();
        startTimerHz (25);
    }

    void paint (Graphics& g) override { g.fillAll (ink); }
    void paintOverChildren (Graphics& g) override
    {
        if (hover)
        {
            g.setColour (mint);
            g.drawRoundedRectangle (getLocalBounds().reduced (5).toFloat(), 8, 3);
        }
    }

    void resized() override
    {
        board.setBounds (getLocalBounds());
        auto area = getLocalBounds().reduced (20, 12);
        auto head = area.removeFromTop (74);
        mute.setBounds (head.removeFromRight (166).reduced (4));
        settings.setBounds (head.removeFromRight (132).reduced (4));
        auto meters = head.removeFromRight (jmin (220, head.getWidth() / 3)).reduced (10, 4);
        inMeter.setBounds (meters.removeFromTop (26));
        outMeter.setBounds (meters);
        current.setBounds (head.removeFromTop (28));
        transport.setBounds (head.removeFromTop (20));
        device.setBounds (head);
        area.removeFromTop (10);
        statusLine.setBounds (area.removeFromBottom (34));
        auto stats = area.removeFromBottom (34);
        instant.setBounds (stats.removeFromLeft (220));
        showLatency.setBounds (stats.removeFromLeft (96));
        autoResume.setBounds (stats.removeFromLeft (132));
        pdc.setBounds (stats.removeFromLeft (112).reduced (3));
        if (stats.getWidth()>=380)
            showFxMeters.setBounds (stats.removeFromLeft (110));
        else
            showFxMeters.setBounds (stats.removeFromRight (104));
        auto left = area.removeFromLeft (262);
        area.removeFromLeft (22);
        licence.setBounds (stats.removeFromRight (82).reduced (2));
        latency.setBounds (stats);
        auto bar = left.removeFromTop (42);
        previous.setBounds (bar.removeFromLeft (45).reduced (2));
        next.setBounds (bar.removeFromRight (45).reduced (2));
        bankTitle.setBounds (bar);
        auto transfer = left.removeFromBottom (34);
        importButton.setBounds (transfer.removeFromLeft (131).reduced (2));
        exportButton.setBounds (transfer.reduced (2));
        auto actions = left.removeFromBottom (42);
        save.setBounds (actions.removeFromRight (74).reduced (2));
        load.setBounds (actions.removeFromRight (89).reduced (2));
        prepare.setBounds (actions.reduced (2));
        preset.setBounds (left.removeFromBottom (36).reduced (2));
        slotTitle.setBounds (left.removeFromBottom (24));
        for (int i = 0; i < 8; ++i)
            slots[(size_t) i].setBounds (left.removeFromTop (left.getHeight() / (8 - i)).reduced (2));
        auto strip = area.removeFromTop (42);
        add.setBounds (strip.removeFromRight (125).reduced (2));
        mapButton.setBounds (strip.removeFromLeft (115).reduced (2));
        inputSend.setBounds (strip.removeFromRight (112).reduced (2));
        input.setBounds (strip.reduced (10, 3));
        area.removeFromTop (4);
        viewport.setBounds (area);
        empty.setBounds (area);
        positionRows();
    }

    bool keyPressed (const KeyPress& k) override
    {
        if (k == KeyPress::escapeKey)
        {
            engine.setMuted (true);
            updateMute();
            return true;
        }
        if (preset.hasKeyboardFocus (true) || k.getModifiers().isAnyModifierKeyDown()) return false;
        const int number = k.getTextCharacter() - '1';
        if (number < 0 || number >= 8) return false;
        const int index = selected / 8 * 8 + number;
        recallReady (index);
        return true;
    }

    bool isInterestedInFileDrag (const StringArray& files) override
    {
        for (auto& path : files)
            if (hostfile::formatForPath(path).isNotEmpty()) return true;
        return false;
    }
    void fileDragEnter (const StringArray&, int, int) override { hover = true; repaint(); }
    void fileDragExit (const StringArray&) override { hover = false; repaint(); }
    void filesDropped (const StringArray& files, int, int) override
    {
        hover = false;
        repaint();
        for (const auto& path : files)
            if (hostfile::formatForPath(path).isNotEmpty() && ! addFile (File (path))) break;
    }

private:
    void browse()
    {
        auto folder = File::getSpecialLocation (File::globalApplicationsDirectory)
                          .getChildFile ("Common Files/VST3");
        chooser = std::make_unique<FileChooser> ("Select a trusted VST3 plug-in or VST2 DLL", folder, "*.vst3;*.dll", false);
        chooser->launchAsync (FileBrowserComponent::openMode | FileBrowserComponent::canSelectFiles
                            | FileBrowserComponent::canSelectDirectories | FileBrowserComponent::canSelectMultipleItems,
            [safe = SafePointer<LivePanel> (this)] (const FileChooser& dialog)
            {
                if (safe == nullptr) return;
                for (const auto& file : dialog.getResults())
                    if (! safe->addFile (file)) break;
            });
    }

    bool addFile (const File& file)
    {
        if (hostfile::formatForPath(file.getFullPathName()).isEmpty())
            return report ("Choose a VST3 plug-in or Windows x64 VST2 DLL.");
        return report (engine.addPlugin (file), "Added " + file.getFileName());
    }

    void openSettings()
    {
        if (dialog != nullptr && dialog->isVisible()) { dialog->toFront (true); return; }
        dialog.deleteAndZero();
        engine.setMuted (true);
        updateMute();
        DialogWindow::LaunchOptions opts;
        opts.dialogTitle = "Audio + MIDI   /   Output muted";
        opts.dialogBackgroundColour = surface;
        opts.useNativeTitleBar = true;
        opts.resizable = true;
        opts.componentToCentreAround = this;
        auto* selector = new AudioDeviceSelectorComponent (engine.deviceManager(), 1, 64, 1, 2,
                                                            true, false, false, false);
        selector->setSize (600, 540);
        opts.content.setOwned (selector);
        dialog = opts.launchAsync();
        updateMute();
        report ({}, "Output muted for setup. Select MIDI inputs for Program Change and MIDI Learn, then unmute manually.");
    }

    void toggleMute()
    {
        if (settingsOpen()) return;
        if (engine.muted() && (engine.sampleRate() <= 0 || input.getSelectedId() == 0))
        {
            report ("Choose an audio device and guitar input in Audio + MIDI first.");
            return;
        }
        const bool enabling = engine.muted();
        engine.setMuted (! enabling);
        if (enabling && engine.muted())
            report ("Output still muted. Check the audio device and plug-ins before retrying.");
        updateMute();
    }

    bool settingsOpen() const { return dialog != nullptr && dialog->isVisible(); }

    void updateMute()
    {
        const bool locked = settingsOpen();
        mute.setEnabled (! locked);
        mute.setButtonText (locked ? "MUTED  /  Setup" : engine.muted() ? "MUTED  /  Enable" : "LIVE  /  Mute [Esc]");
        style (mute, engine.muted() ? amber : red, ink);
        mute.setTitle (locked ? "Output locked during setup" : engine.muted() ? "Enable audio output" : "Emergency mute");
    }

    void select (int slot)
    {
        selected = jlimit (0, 127, slot);
        preset.setText (engine.presetName (selected), false);
        refreshBank();
    }

    bool bankNeedsRefresh() const
    {
        const int base = selected / 8 * 8;
        for (int i = 0; i < 8; ++i)
            if (bankReady[(size_t) i] != engine.ready (base + i)) return true;
        return false;
    }

    void refreshBank()
    {
        const int base = selected / 8 * 8;
        previous.setEnabled (base > 0);
        next.setEnabled (base < 120);
        bankTitle.setText ("  BANK " + String (1 + base / 8) + " / 16", dontSendNotification);
        for (int i = 0; i < 8; ++i)
        {
            const int slot = base + i;
            auto& b = slots[(size_t) i];
            const auto name = engine.presetName (slot);
            const bool ready = engine.ready (slot);
            bankReady[(size_t) i] = ready;
            const auto prefix = slot == engine.activeSlot() ? (engine.chainApplied() ? "[On rack]  " : "[Queued]  ")
                                                             : slot == selected ? "[Selected]  " : "";
            b.setButtonText (prefix + pc (slot) + (ready ? "  [Ready]  " : "  ") + (name.isEmpty() ? "Empty" : name));
            b.setTitle (prefix + pc (slot) + (ready ? ", ready, " : ", ") + (name.isEmpty() ? "empty" : name));
            style (b, slot == engine.activeSlot() ? mint : slot == selected ? amber : surface,
                   slot == engine.activeSlot() || slot == selected ? ink : ready ? paper : dim);
        }
        const bool exists = engine.presetName (selected).isNotEmpty();
        exportButton.setEnabled (exists);
        load.setEnabled (exists);
        prepare.setEnabled (exists && ! engine.ready (selected));
        slotTitle.setText ("Save to " + pc (selected), dontSendNotification);
    }

    void transferPreset (bool importing)
    {
        const int target = selected;
        auto base = File::getSpecialLocation (File::userDocumentsDirectory);
        if (! importing) base = base.getChildFile ("LivePreset-" + String (target) + ".xml");
        chooser = std::make_unique<FileChooser> (
            (importing ? "Import trusted preset to " : "Export saved preset from ") + pc (target), base, "*.xml");
        chooser->launchAsync ((importing ? FileBrowserComponent::openMode : FileBrowserComponent::saveMode)
                              | FileBrowserComponent::canSelectFiles,
            [safe = SafePointer<LivePanel> (this), target, importing] (const FileChooser& picker)
            {
                if (! safe || picker.getResult() == File()) return;
                auto file = picker.getResult();
                if (! importing && ! file.hasFileExtension ("xml")) file = file.withFileExtension ("xml");
                const bool overwrite = importing || file.exists();
                auto finish = [safe, target, file, importing, overwrite] (int ok)
                {
                    if (! safe || ! ok) return;
                    if (! importing)
                    {
                        safe->report (safe->engine.exportPreset (target, file, overwrite),
                                      "Exported " + pc (target) + ". XML only; same plug-in paths required.");
                        return;
                    }
                    if (safe->report (safe->engine.importPreset (target, file, overwrite),
                                      "Imported " + pc (target) + ". Use Recall to activate."))
                        safe->select (target);
                };
                if (! overwrite) { finish (1); return; }
                AlertWindow::showOkCancelBox (MessageBoxIconType::WarningIcon,
                    importing ? "Import to " + pc (target) + "?" : String ("Replace existing file?"),
                    importing ? "Replace any saved preset in " + pc (target)
                              + " with " + file.getFileName()
                              + "? Only import trusted XML. This loads native plug-ins from the original paths."
                              : file.getFullPathName(),
                    importing ? "Import" : "Overwrite", "Cancel", safe.getComponent(),
                    ModalCallbackFunction::create (finish));
            });
    }

    void saveSelected()
    {
        const auto name = preset.getText().trim();
        const auto chain = engine.chainSerial();
        if (name.isEmpty()) { report ("Enter a preset name before saving."); return; }
        auto finish = [safe = SafePointer<LivePanel> (this), target = selected, name, chain] (int result)
        {
            if (!result || !safe) return;
            if (!safe->engine.isCurrentChain (chain)) {
                safe->report ("Chain changed. Check the rack and press Save again.");
                return;
            }
            if (safe->report (safe->engine.savePreset (target, name), "Saved " + pc (target)))
                safe->select (target);
        };
        if (engine.presetName (selected).isEmpty()) { finish (1); return; }
        AlertWindow::showOkCancelBox (MessageBoxIconType::WarningIcon, "Overwrite " + pc (selected) + "?",
            "Replace \"" + engine.presetName (selected) + "\" with the current chain?",
            "Overwrite", "Cancel", this, ModalCallbackFunction::create (finish));
    }

    void recallReady (int index)
    {
        if (engine.ready (index)) { if (selected!=index) select (index); recall(); }
        else if (engine.presetName (index).isEmpty()) report (pc (index) + ": empty slot. Audio unchanged.");
        else report (pc (index) + ": not ready. Use Preload first. Audio unchanged.");
    }

    void recall()
    {
        report (engine.recall (selected), "Switch requested: " + pc (selected));
        refreshBank();
    }

    void effectGain (int index, bool inputSide, Component& anchor)
    {
        if (!rackIsCurrent()) return;
        const auto fx = engine.plugins();
        if (!isPositiveAndBelow (index,(int)fx.size())) return;
        const auto serial = engine.chainSerial();
        const auto& node = fx[(size_t)index];
        auto slider = std::make_unique<Slider> (Slider::LinearHorizontal,Slider::TextBoxRight);
        slider->setSize (320,56);
        slider->setTitle (inputSide ? "Effect input gain" : "Effect output gain");
        slider->setTextBoxStyle (Slider::TextBoxRight,false,82,24);
        slider->setTextValueSuffix (" dB");
        slider->setRange (LiveEngine::minReturnLevel*0.1,LiveEngine::maxReturnLevel*0.1,0.1);
        slider->setDoubleClickReturnValue (true,0.0);
        slider->setValue ((inputSide ? node.inputGain : node.outputGain)*0.1,dontSendNotification);
        slider->onValueChange = [safe = SafePointer<LivePanel>(this),index,inputSide,serial,raw = slider.get()] {
            if (!safe || !safe->engine.isCurrentChain (serial)) return;
            safe->report (safe->engine.setEffectGain (index,inputSide,roundToInt(raw->getValue()*10)),
                          "Effect gain changed. Save to keep it.");
        };
        CallOutBox::launchAsynchronously (std::move(slider),anchor.getScreenBounds(),nullptr);
    }

    void routingMenu (int index, Component& anchor)
    {
        using Mode = LiveEngine::RouteMode;
        const auto fx = engine.plugins();
        const auto count = (int) fx.size();
        const auto serial = engine.chainSerial();
        PopupMenu menu, inputs, modes, sends;
        const auto name = [&](int i) { return String (i+1) + "  " + fx[(size_t) i].name; };
        if (index>=0)
        {
            const auto& node = fx[(size_t) index];
            if (&anchor == &signalMap)
            {
                const int source = node.source == LiveEngine::previousEffect ? index - 1 : node.source;
                menu.addSectionHeader ("#" + name (index));
                if (source >= 0)
                    menu.addItem (301, "Disconnect #" + String (source + 1) + " > #" + String (index + 1)
                                       + " (reset to Host input)");
                menu.addItem (302, "Bypass", true, node.bypassed);
                menu.addSeparator();
            }
            inputs.addItem (1,"Previous (serial)",true,node.source==LiveEngine::previousEffect);
            inputs.addItem (2,"Host input",true,node.source==LiveEngine::hostInput);
            for (int i=0; i<index; ++i) inputs.addItem (3+i,name(i),true,node.source==i);
            menu.addSubMenu ("Input from",inputs);
            const char* labels[] = {"Stereo","L only (keep R)","R only (keep L)","Swap L/R before VST"};
            for (int i=0; i<4; ++i) modes.addItem (100+i,labels[i],true,int(node.mode)==i);
            menu.addSubMenu ("Channel mode",modes);
            if (node.isReturn)
                menu.addItem (300,"Return level: " + String (node.returnLevel * 0.1, 1) + " dB");
        }
        for (int i=index+1; i<count; ++i)
        {
            const auto source = fx[(size_t) i].source==LiveEngine::previousEffect ? i-1 : fx[(size_t) i].source;
            const auto label = source==index ? name(i) + (index>=0 ? "  >  Reset to Host input" : "  (Host input)")
                            : name(i) + "  (currently: " + (source<0 ? "Host input" : name(source)) + ")";
            sends.addItem (200+i,label,source!=index || index>=0,source==index);
        }
        if (index<0) menu = std::move(sends);
        else menu.addSubMenu ("Output sends",sends,index+1<count);
        if (!menu.getNumItems()) { report ("Add a VST first."); return; }
        auto options = PopupMenu::Options().withTargetComponent (&anchor);
        if (&anchor == &signalMap) options = options.withMousePosition();
        const auto popupArea = &anchor == &signalMap
            ? Rectangle<int> (1, 1).withPosition (Desktop::getMousePosition()) : anchor.getScreenBounds();
        menu.showMenuAsync (options,
            [safe = SafePointer<LivePanel> (this), button = SafePointer<Component> (&anchor),index,serial,fx,popupArea] (int id)
            {
                if (!safe || !safe->engine.isCurrentChain(serial) || id<=0) return;
                if (id == 301 || id == 302)
                {
                    const auto& node = fx[(size_t) index];
                    const int source = node.source == LiveEngine::previousEffect ? index - 1 : node.source;
                    safe->report (id == 301 ? safe->engine.setSend (source, index, false)
                                            : safe->engine.setBypass (index, !node.bypassed),
                                  "Effect changed. Save to keep it.");
                    return;
                }
                if (id==300)
                {
                    if (!button) return;
                    auto slider = std::make_unique<Slider>(Slider::LinearHorizontal,Slider::TextBoxRight);
                    slider->setSize (320,56);
                    slider->setTitle ("Parallel return level");
                    slider->setTextBoxStyle (Slider::TextBoxRight,false,82,24);
                    slider->setTextValueSuffix (" dB");
                    slider->setRange (LiveEngine::minReturnLevel * 0.1, LiveEngine::maxReturnLevel * 0.1, 0.1);
                    slider->setDoubleClickReturnValue (true,0.0);
                    slider->setValue (fx[(size_t) index].returnLevel * 0.1,dontSendNotification);
                    slider->onValueChange = [safe,index,serial,raw = slider.get()] {
                        if (!safe || !safe->engine.isCurrentChain(serial)) return;
                        safe->report (safe->engine.setReturnLevel(index,roundToInt(raw->getValue()*10)),
                                      "Return level changed. Save to keep it.");
                    };
                    CallOutBox::launchAsynchronously (std::move(slider),popupArea,nullptr);
                    return;
                }
                if (id>=200)
                {
                    const auto target = id-200;
                    if (!isPositiveAndBelow(target,(int) fx.size())) return;
                    const auto input = fx[(size_t) target].source==LiveEngine::previousEffect
                        ? target-1 : fx[(size_t) target].source;
                    safe->report (safe->engine.setSend(index,target,input!=index),"Routing changed. Save to keep it.");
                }
                else if (index>=0)
                {
                    const auto& node = fx[(size_t) index];
                    safe->report (safe->engine.setRouting(index,id>=100 ? node.source : id-3,
                        id>=100 ? static_cast<Mode>(id-100) : node.mode),"Routing changed. Save to keep it.");
                }
            });
    }

    void midiMenu (int index)
    {
        if (index<0 || !isPositiveAndBelow(index,int(rows.size())) || !rackIsCurrent()) return;
        if (engine.isMidiLearning (index))
        {
            engine.cancelMidiLearn();
            report ({}, "MIDI Learn cancelled.");
            return;
        }
        const auto serial = engine.chainSerial();
        auto targets = engine.midiTargets (index);
        PopupMenu menu, choose, remove;
        if (targets.empty())
        {
            report ("This effect has no automatable parameters.");
            return;
        }
        menu.addItem (1, "Learn by turning a plug-in knob");
        bool hasMapping = false;
        for (int i = 0; i < (int) targets.size(); ++i)
        {
            const auto& target = targets[(size_t) i];
            const auto label = target.channel<0 ? target.name
                : target.name + "  [CH " + String (target.channel) + " / CC " + String (target.cc) + "]";
            choose.addItem (2+i*2, label);
            if (target.channel>=0)
            {
                remove.addItem (3+i*2, label);
                hasMapping = true;
            }
        }
        menu.addSubMenu ("Choose parameter instead", choose);
        menu.addSubMenu ("Remove assignment", remove, hasMapping);
        menu.showMenuAsync (PopupMenu::Options().withTargetComponent (&rows[(size_t) index]->midi),
            [safe = SafePointer<LivePanel> (this), index, serial, targets = std::move (targets)] (int id)
            {
                if (!safe || id==0 || !safe->engine.isCurrentChain (serial)) return;
                const auto inputs = MidiInput::getAvailableDevices();
                if ((id==1 || id%2==0) && std::none_of (inputs.begin(),inputs.end(),[&](const auto& d) {
                    return safe->engine.deviceManager().isMidiInputDeviceEnabled(d.identifier);
                })) { safe->report ("No MIDI input enabled. Open Setup (mutes) and enable your controller."); return; }
                if (id==1) { safe->messageTicks = 0; safe->report (safe->engine.armMidiLearn (index)); return; }
                const auto targetIndex = (id-2)/2;
                if (id<2 || !isPositiveAndBelow (targetIndex,(int) targets.size())) return;
                const auto& param = targets[(size_t) targetIndex].id;
                safe->messageTicks = 0;
                safe->report (id%2 ? safe->engine.removeMidiBinding (index,param)
                                    : safe->engine.armMidiLearn (index,param));
            });
    }

    void positionRows()
    {
        const int rowHeight = showFxMeters.getToggleState() ? 152 : 130;
        rack.setSize (jmax (1, viewport.getWidth() - viewport.getScrollBarThickness() - 3),
                      jmax (1, (int) rows.size() * rowHeight));
        signalMap.setSize (rack.getWidth(), signalMap.contentHeight());
        int y = 0;
        for (auto& row : rows)
        {
            row->setBounds (0, y, rack.getWidth(), rowHeight);
            y += rowHeight;
        }
    }

    bool rackIsCurrent() const { return engine.isCurrentChain (rackSerial); }

    void refreshChain()
    {
        const auto serial = engine.chainSerial();
        const bool changed = rackSerial!=serial;
        rackSerial = serial;
        // Only rebuild on the timer, never destroy a button from its own callback.
        const auto plugins = engine.plugins();
        while (rows.size() > plugins.size()) rows.pop_back();
        while (rows.size() < plugins.size())
        {
            const int index = (int) rows.size();
            auto& row = *rows.emplace_back (std::make_unique<FxRow>());
            rack.addAndMakeVisible (row);
            row.edit.onClick = [this, index] { if (!rackIsCurrent()) return; report (engine.openEditor (index)); };
            row.inputGain.onClick = [this,index] { effectGain(index,true,rows[(size_t)index]->inputGain); };
            row.outputGain.onClick = [this,index] { effectGain(index,false,rows[(size_t)index]->outputGain); };
            row.route.onClick = [this, index] { if (!rackIsCurrent()) return; routingMenu (index,rows[(size_t) index]->route); };
            row.midi.onClick = [this, index] { if (!rackIsCurrent()) return; midiMenu (index); };
            row.up.onClick = [this, index] { if (!rackIsCurrent()) return; report (engine.movePlugin (index, -1)); };
            row.down.onClick = [this, index] { if (!rackIsCurrent()) return; report (engine.movePlugin (index, 1)); };
            row.remove.onClick = [this, index] { if (!rackIsCurrent()) return; report (engine.removePlugin (index)); };
            row.toggle.onClick = [this, index]
            {
                if (!rackIsCurrent()) return;
                auto now = engine.plugins();
                if (index < (int) now.size()) report (engine.setBypass (index, ! now[(size_t) index].bypassed));
            };
        }
        for (size_t i = 0; i < plugins.size(); ++i)
        {
            auto& row = *rows[i];
            const auto& fx = plugins[i];
            row.setMeters (showFxMeters.getToggleState());
            row.inputGain.setButtonText ("IN " + String(fx.inputGain*0.1,1) + " dB");
            row.outputGain.setButtonText ("OUT " + String(fx.outputGain*0.1,1) + " dB");
            row.inputGain.setTitle ("Input gain for " + fx.name);
            row.outputGain.setTitle ("Output gain for " + fx.name);
            if (changed) { row.inputLevel.reset(); row.outputLevel.reset(); }
            row.title.setText (String ((int) i + 1) + "   " + fx.name, dontSendNotification);
            row.edit.setTitle ("Open effect " + String ((int) i + 1) + " " + fx.name + " editor");
            row.route.setTitle ("Routing for effect " + String ((int) i + 1) + " " + fx.name);
            row.midi.setTitle ("MIDI Learn for effect " + String ((int) i + 1) + " " + fx.name);
            row.remove.setTitle ("Remove effect " + String ((int) i + 1) + " " + fx.name);
            row.up.setTitle ("Move effect " + String ((int) i + 1) + " " + fx.name + " up");
            row.down.setTitle ("Move effect " + String ((int) i + 1) + " " + fx.name + " down");
            row.title.setColour (Label::textColourId, fx.bypassed ? dim : paper);
            const char* modes[] = {"L/R","L only","R only","Swap"};
            const auto source = fx.source==LiveEngine::previousEffect ? (i==0 ? String ("Input") : "#" + String ((int) i) + " (Prev)")
                              : fx.source<0 ? "Input" : "#" + String (fx.source+1);
            row.delay.setText (String(source) + " > " + modes[int(fx.mode)]
                + (fx.isReturn ? " / Return " + String(fx.returnLevel * 0.1,1) + " dB" : String())
                + (showLatency.getToggleState() ? " / " + String(fx.latency) + " smp" : String()), dontSendNotification);
            row.midiState.setText (engine.midiSummary ((int) i), dontSendNotification);
            row.midi.setButtonText (engine.isMidiLearning ((int) i) ? "Cancel" : "MIDI");
            row.toggle.setButtonText (fx.bypassed ? "Bypass" : "ON");
            style (row.toggle, fx.bypassed ? key : mint, fx.bypassed ? dim : ink);
            row.up.setEnabled (i != 0);
            row.down.setEnabled (i + 1 < plugins.size());
        }
        const bool mapping = viewport.getViewedComponent() == &signalMap;
        if (changed) signalMap.cancelGesture();
        if (mapping) signalMap.update (plugins);
        empty.setVisible (rows.empty() && ! mapping);
        positionRows();
    }

    bool report (String error, String success = {})
    {
        const bool ok = error.isEmpty();
        if (! ok || success.isNotEmpty())
        {
            message = ok ? success : error;
            statusLine.setColour (Label::textColourId, ok ? paper : amber);
            messageTicks = ok ? 100 : 225;
            statusLine.setText (message, dontSendNotification);
        }
        return ok;
    }

    void refreshInput()
    {
        StringArray channels;
        if (auto* d = engine.deviceManager().getCurrentAudioDevice())
        {
            const auto active = d->getActiveInputChannels();
            const auto names = d->getInputChannelNames();
            for (int i = active.findNextSetBit (0); i >= 0; i = active.findNextSetBit (i + 1))
                channels.add ("IN " + String (i + 1) + "   " + names[i]);
        }
        syncInput (channels);
    }

    void syncInput (const StringArray& channels)
    {
        // ComboBox.onChange is asynchronous. A timer poll must not revert a
        // fresh selection to the old engine index while that callback waits.
        if (channels == lastInputs) return;
        lastInputs = channels;
        input.clear (dontSendNotification);
        input.addItemList (channels, 1);
        if (! channels.isEmpty() && ! isPositiveAndBelow (engine.inputChannel(), channels.size()))
            engine.setInputChannel (0);
        input.setSelectedId (channels.isEmpty() ? 0 : engine.inputChannel() + 1, dontSendNotification);
    }

    void changePdc(bool enabled) {
        report (engine.setDelayCompensation(enabled),enabled ? "PDC on. Save to keep it." : "PDC off. Save to keep it.");
        updatePdc();
    }

    void updatePdc() {
        pdc.setButtonText (engine.delayCompensationNeedsRefresh() ? "PDC: Paused" : engine.delayCompensation() ? "PDC: On" : "PDC: Off");
    }

    void timerCallback() override
    {
        inMeter.update (engine.inputPeak());
        outMeter.update (engine.peak());
        if (showFxMeters.getToggleState() && rackIsCurrent())
            for (size_t i=0;i<rows.size();++i)
            {
                const auto peaks = engine.takeEffectPeaks ((int)i);
                if (rows[i]->getBounds().intersects (viewport.getViewArea()))
                {
                    rows[i]->inputLevel.update (peaks.in);
                    rows[i]->outputLevel.update (peaks.out);
                }
                else { rows[i]->inputLevel.reset(); rows[i]->outputLevel.reset(); }
            }
        if (messageTicks > 0) --messageTicks;
        const auto applied = engine.chainApplied();
        if (++tick % 5 != 1 && lastSlot == engine.activeSlot() && lastApplied == applied && rackIsCurrent()) return;
        refreshInput();
        refreshChain();
        updateMute();
        updatePdc();
        if (lastSlot != engine.activeSlot() || lastApplied != applied)
        {
            lastApplied = applied;
            lastSlot = engine.activeSlot();
            refreshBank();
        }
        // Device changes can invalidate preloaded chains without a preset change.
        if (bankNeedsRefresh()) refreshBank();
        const auto hz = engine.sampleRate();
        const bool failed = engine.activeRenderFailed();
        const String chainState = hz <= 0 ? "Offline" : failed ? "VST error" : !applied ? "Switching" : engine.muted() ? "Muted" : "Live";
        current.setText (lastSlot >= 0 ? chainState + "  B" + String (lastSlot / 8 + 1) + "  " + pc (lastSlot) + "  " + engine.presetName (lastSlot)
                                       : chainState + "   /   Live chain", dontSendNotification);
        transport.setText (hz > 0 ? String (hz / 1000.0, 1) + " kHz  /  " + String (engine.blockSize()) + " smp"
                                  : "Rate and buffer unavailable", dontSendNotification);
        const int cpu = roundToInt (engine.deviceManager().getCpuUsage() * 100);
        device.setColour (Label::textColourId, cpu >= 85 ? amber : dim);
        device.setText (hz > 0 ? engine.deviceManager().getCurrentAudioDeviceType() + "  /  "
                        + "CPU " + String (cpu) + "%" : "Audio offline", dontSendNotification);
        latency.setText (estimate (engine.deviceLatency(), engine.pluginLatency(), hz), dontSendNotification);
        const auto state = engine.status();
        if (state != lastEngineStatus) {
            if (failed || state.startsWith ("PC ") || lastEngineStatus.startsWith ("PC ")) messageTicks = 0;
            lastEngineStatus = state;
        }
        if (messageTicks == 0)
        {
            statusLine.setColour (Label::textColourId, state.isEmpty() ? dim : amber);
            const String hint = hz<=0 ? "Open Setup (mutes) and choose an audio device."
                              : input.getSelectedId()==0 ? "Choose a guitar input channel."
                              : settingsOpen() ? "Close Setup before enabling output."
                              : engine.muted() ? "Output muted. Lower your monitors, then click Enable."
                              : "Preload before playing. Keys 1-8 recall ready slots. MIDI PC: 0-127.";
            statusLine.setText (state.isEmpty() ? hint : state, dontSendNotification);
        }
    }

    LiveEngine engine;
    LookAndFeel_V4 theme;
    TextButton mapButton { "Signal map" };
    SignalMap signalMap;
    Component board, rack;
    Viewport viewport;
    std::vector<std::unique_ptr<FxRow>> rows;
    std::array<TextButton, 8> slots;
    Label current, transport, device, statusLine, empty, bankTitle, latency, slotTitle;
    Meter inMeter { "IN" }, outMeter { "OUT" };
    TextButton previous { "<" }, next { ">" }, settings { "Setup (mutes)" }, mute,
               add { "+  Add VST" }, load { "Recall" }, save { "Save" }, prepare { "Preload" };
    ToggleButton autoResume { "Auto-resume" };
    ToggleButton showFxMeters { "FX meters" }, showLatency { "Latency" }, instant { "One-click recall (ready slots)" };
    ComboBox input;
    TextEditor preset;
    String message, lastEngineStatus;
    StringArray lastInputs;
    int selected = 0, lastSlot = -2, messageTicks = 0;
    unsigned tick = 0;
    std::uint64_t rackSerial = 0;
    bool hover = false, lastApplied = false;
    std::array<bool, 8> bankReady{};
    TextButton pdc { "PDC: Off" }, licence { "License" };
    TextButton inputSend { "Input sends" };
    TextButton importButton { "Import XML" }, exportButton { "Export XML" };
    std::unique_ptr<FileChooser> chooser;
    SafePointer<DialogWindow> dialog;
};
}

std::unique_ptr<juce::Component> makeLivePanel()
{
    auto panel = std::make_unique<LivePanel>();
    juce::MessageManager::callAsync ([safe = juce::Component::SafePointer<LivePanel> (panel.get())]
    {
        if (safe != nullptr) safe->start();
    });
    return panel;
}

int runUiSmokeTest()
{
    LivePanel panel;
    if (! panel.isInterestedInFileDrag ({ "Test.VsT3" })
        #if JUCE_WINDOWS
        || ! panel.isInterestedInFileDrag ({ "Test.DlL" })
       #endif
        || panel.isInterestedInFileDrag ({ "Test.dll.txt", "Track.wav" })) return 1;
    if (! estimate (128, 64, 48000).contains ("4.00 ms")
        || ! estimate (128, 64, 0).contains ("unavailable")) return 2;
    if (! panel.smokeCheck()) return 4;
    for (auto size : { juce::Point<int> (860, 550), juce::Point<int> (1040, 680) })
    {
        panel.setSize (size.x, size.y);
        if (! panel.createComponentSnapshot (panel.getLocalBounds()).isValid()) return 3;
    }
    return 0;
}

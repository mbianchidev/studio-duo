#include "MainComponent.h"

#include "AudioExportOptionsComponent.h"
#include "ClipEffectsComponent.h"
#include "DrumKitTuningComponent.h"
#include "NumericInput.h"
#include "ReentrancySafeTimer.h"
#include "SpectrumExportOptionsComponent.h"
#include "TransportSettingsComponent.h"
#include "automation/AutomationRecorder.h"
#include "audio/AudioDeviceProbe.h"
#include "devices/DrumDeviceProcessor.h"
#include "logging/StudioLogger.h"
#include "platform/WorkerExecutable.h"
#include "update/UpdateSettingsComponent.h"
#include "plugin_host/PluginStateStore.h"
#include "plugin_host/PluginIsolationPolicy.h"
#include "model/PluginRack.h"
#if JUCE_WINDOWS
#include "platform/WindowsCrashHandler.h"
#endif
#include "reamp/ReampSnapshotService.h"
#include "render/RenderEngine.h"

#include <StudioDuoBrandData.h>
#include <juce_cryptography/juce_cryptography.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <map>
#include <numeric>
#include <set>
#include <system_error>

namespace studio
{
namespace
{
constexpr int mainHeaderHeight = 64;
constexpr int transportFooterHeight = 44;

struct DrumPresetTarget
{
    juce::String insertId;
    PluginParameterDescriptor parameter;
};

const StudioAudioEngine::PluginRuntimeStatus* findDrumRuntime(
    const Track* track,
    const std::vector<StudioAudioEngine::PluginRuntimeStatus>& statuses,
    const juce::String& insertId = {})
{
    if (track == nullptr)
        return nullptr;
    for (const auto& insert : track->inserts)
    {
        if (!insert.bundledDevice || PluginRack::isBypassed(track->inserts, insert) || insert.recoveryDisabled
            || insert.pluginIdentifier != "studio.device.drum-composer"
            || (insertId.isNotEmpty() && insert.id != insertId))
            continue;
        const auto status = std::find_if(
            statuses.cbegin(), statuses.cend(),
            [track, &insert](const auto& candidate)
            {
                return candidate.trackId == track->id && candidate.insertId == insert.id
                    && candidate.state == StudioAudioEngine::PluginRuntimeStatus::State::ready;
            });
        if (status != statuses.cend())
            return &*status;
    }
    return nullptr;
}

std::optional<DrumPresetTarget> findDrumPresetTarget(
    const Track* track,
    const std::vector<StudioAudioEngine::PluginRuntimeStatus>& statuses)
{
    const auto* status = findDrumRuntime(track, statuses);
    if (status == nullptr)
        return std::nullopt;
    const auto parameter = std::find_if(
        status->parameters.cbegin(), status->parameters.cend(),
        [](const auto& candidate) { return candidate.id == "kitPreset"; });
    if (parameter != status->parameters.cend())
        return DrumPresetTarget { status->insertId, *parameter };
    return std::nullopt;
}

#if JUCE_WINDOWS
class ScopedWindowsCrashContext final
{
public:
    explicit ScopedWindowsCrashContext(
        WindowsCrashContext context) noexcept
        : previous(
            WindowsCrashHandler::exchangeContext(
                context))
    {
    }

    ~ScopedWindowsCrashContext()
    {
        WindowsCrashHandler::exchangeContext(previous);
    }

private:
    WindowsCrashContext previous;
};
#endif

bool sameAutomationTarget(const AutomationTarget& left,
                          const AutomationTarget& right)
{
    return left == right;
}

AutomationTargetType volumeAutomationType(const Track& track)
{
    return track.type == TrackType::vca
        ? AutomationTargetType::vcaVolume
        : AutomationTargetType::trackVolume;
}

double normalizedDecibels(float decibels)
{
    return juce::jlimit(
        0.0,
        1.0,
        (static_cast<double>(decibels) + 60.0) / 72.0);
}

void copyPluginStateReference(const PluginInsert& source,
                              PluginInsert& destination)
{
    destination.stateFile = source.stateFile;
    destination.stateHash = source.stateHash;
}

void applyPluginStateReferences(const Project& source,
                                Project& destination)
{
    for (const auto& sourceTrack : source.tracks)
    {
        auto* destinationTrack = destination.findTrack(sourceTrack.id);
        if (destinationTrack == nullptr)
            continue;
        for (const auto& sourceInsert : sourceTrack.inserts)
        {
            const auto destinationInsert = std::find_if(
                destinationTrack->inserts.begin(),
                destinationTrack->inserts.end(),
                [&sourceInsert](const auto& candidate)
                {
                    return candidate.id == sourceInsert.id;
                });
            if (destinationInsert != destinationTrack->inserts.end())
                copyPluginStateReference(
                    sourceInsert,
                    *destinationInsert);
        }
    }
    for (const auto& sourceSnapshot : source.toneSnapshots)
    {
        const auto destinationSnapshot = std::find_if(
            destination.toneSnapshots.begin(),
            destination.toneSnapshots.end(),
            [&sourceSnapshot](const auto& candidate)
            {
                return candidate.id == sourceSnapshot.id;
            });
        if (destinationSnapshot == destination.toneSnapshots.end())
            continue;
        for (const auto& sourceInsert : sourceSnapshot.inserts)
        {
            const auto destinationInsert = std::find_if(
                destinationSnapshot->inserts.begin(),
                destinationSnapshot->inserts.end(),
                [&sourceInsert](const auto& candidate)
                {
                    return candidate.id == sourceInsert.id;
                });
            if (destinationInsert != destinationSnapshot->inserts.end())
                copyPluginStateReference(
                    sourceInsert,
                    *destinationInsert);
        }
    }
    for (const auto& sourceSnapshot : source.mixerSnapshots)
    {
        const auto destinationSnapshot = std::find_if(
            destination.mixerSnapshots.begin(),
            destination.mixerSnapshots.end(),
            [&sourceSnapshot](const auto& candidate)
            {
                return candidate.id == sourceSnapshot.id;
            });
        if (destinationSnapshot == destination.mixerSnapshots.end())
            continue;
        for (const auto& sourceTrack : sourceSnapshot.tracks)
        {
            const auto destinationTrack = std::find_if(
                destinationSnapshot->tracks.begin(),
                destinationSnapshot->tracks.end(),
                [&sourceTrack](const auto& candidate)
                {
                    return candidate.trackId == sourceTrack.trackId;
                });
            if (destinationTrack == destinationSnapshot->tracks.end())
                continue;
            for (const auto& sourceInsert : sourceTrack.inserts)
            {
                const auto destinationInsert = std::find_if(
                    destinationTrack->inserts.begin(),
                    destinationTrack->inserts.end(),
                    [&sourceInsert](const auto& candidate)
                    {
                        return candidate.id == sourceInsert.id;
                    });
                if (destinationInsert != destinationTrack->inserts.end())
                    copyPluginStateReference(
                        sourceInsert,
                        *destinationInsert);
            }
        }
    }
}

class TrackColourSelector final : public juce::ColourSelector,
                                  private juce::ChangeListener
{
public:
    TrackColourSelector(juce::Colour initial,
                        std::function<void(juce::Colour)> previewCallback,
                        std::function<void(juce::Colour, juce::Colour)> commitCallback)
        : juce::ColourSelector(showColourAtTop
                                   | editableColour
                                   | showSliders
                                   | showColourspace),
          initialColour(initial),
          preview(std::move(previewCallback)),
          commit(std::move(commitCallback))
    {
        setName("Track colour");
        setSize(320, 400);
        setCurrentColour(initialColour, juce::dontSendNotification);
        addChangeListener(this);
    }

    ~TrackColourSelector() override
    {
        removeChangeListener(this);
        const auto selected = getCurrentColour();
        if (selected != initialColour && commit)
            commit(initialColour, selected);
    }

private:
    void changeListenerCallback(juce::ChangeBroadcaster*) override
    {
        if (preview)
            preview(getCurrentColour());
    }

    juce::Colour initialColour;
    std::function<void(juce::Colour)> preview;
    std::function<void(juce::Colour, juce::Colour)> commit;
};

class TrackQuickEditor final : public juce::Component
{
public:
    TrackQuickEditor(juce::String currentName,
                     juce::Colour currentColour,
                     std::function<void(juce::String, juce::Colour)> applyCallback)
        : colourSelector(juce::ColourSelector::showColourAtTop
                             | juce::ColourSelector::editableColour
                             | juce::ColourSelector::showSliders
                             | juce::ColourSelector::showColourspace),
          apply(std::move(applyCallback))
    {
        nameEditor.setText(std::move(currentName), false);
        nameEditor.setTitle("Track name");
        nameEditor.setName("Track name");
        nameEditor.setDescription("Enter a non-empty track name, then apply or press Return.");
        nameEditor.setWantsKeyboardFocus(true);
        nameEditor.setSelectAllWhenFocused(true);
        nameEditor.setColour(juce::TextEditor::backgroundColourId,
                             juce::Colour(StudioColours::panel));
        nameEditor.setColour(juce::TextEditor::outlineColourId,
                             juce::Colour(StudioColours::border));
        nameEditor.setColour(juce::TextEditor::focusedOutlineColourId,
                             juce::Colour(StudioColours::orange));
        nameEditor.onReturnKey = [this] { applyAndClose(); };
        nameEditor.onEscapeKey = [this] { close(); };
        addAndMakeVisible(nameEditor);
        nameError.setTitle("Track name validation");
        nameError.setColour(juce::Label::textColourId, juce::Colour(StudioColours::text));
        nameError.setFont(juce::FontOptions(13.0f));
        nameError.setBorderSize({});
        addAndMakeVisible(nameError);

        colourSelector.setTitle("Track colour");
        colourSelector.setName("Track colour");
        colourSelector.setCurrentColour(currentColour,
                                        juce::dontSendNotification);
        addAndMakeVisible(colourSelector);

        applyButton.onClick = [this] { applyAndClose(); };
        cancelButton.onClick = [this] { close(); };
        applyButton.setTitle("Apply track name and colour");
        cancelButton.setTitle("Cancel track appearance edit");
        addAndMakeVisible(applyButton);
        addAndMakeVisible(cancelButton);
        setSize(340, 430);
    }

    void focusName()
    {
        nameEditor.grabKeyboardFocus();
        nameEditor.selectAll();
    }

    void resized() override
    {
        auto bounds = getLocalBounds().reduced(12);
        nameEditor.setBounds(bounds.removeFromTop(34));
        nameError.setBounds(bounds.removeFromTop(26));
        bounds.removeFromTop(8);
        auto buttons = bounds.removeFromBottom(34);
        cancelButton.setBounds(buttons.removeFromRight(92).reduced(2));
        applyButton.setBounds(buttons.removeFromRight(92).reduced(2));
        bounds.removeFromBottom(8);
        colourSelector.setBounds(bounds);
    }

private:
    void applyAndClose()
    {
        const auto name = nameEditor.getText().trim();
        if (name.isEmpty())
        {
            nameError.setText("Error: Enter a track name before applying.", juce::dontSendNotification);
            if (auto* handler = nameError.getAccessibilityHandler())
                handler->notifyAccessibilityEvent(juce::AccessibilityEvent::valueChanged);
            nameEditor.setColour(juce::TextEditor::outlineColourId,
                                 juce::Colour(StudioColours::orange));
            nameEditor.grabKeyboardFocus();
            return;
        }
        if (apply)
            apply(name, colourSelector.getCurrentColour());
        close();
    }

    void close()
    {
        if (auto* callout = findParentComponentOfClass<juce::CallOutBox>())
            callout->dismiss();
    }

    juce::TextEditor nameEditor;
    juce::Label nameError;
    juce::ColourSelector colourSelector;
    juce::TextButton applyButton { "APPLY" };
    juce::TextButton cancelButton { "CANCEL" };
    std::function<void(juce::String, juce::Colour)> apply;
};
}

class MainComponent::PanelResizer final : public juce::Component
{
public:
    explicit PanelResizer(bool verticalToUse)
        : vertical(verticalToUse)
    {
        setMouseCursor(vertical
                           ? juce::MouseCursor::LeftRightResizeCursor
                           : juce::MouseCursor::UpDownResizeCursor);
    }

    std::function<void(int)> onDrag;
    std::function<void()> onDoubleClick;

    void paint(juce::Graphics& graphics) override
    {
        graphics.fillAll(juce::Colour(StudioColours::window));
        graphics.setColour(juce::Colour(
            isMouseOverOrDragging()
                ? StudioColours::orange
                : StudioColours::border));
        if (vertical)
            graphics.fillRect(getWidth() / 2, 0, 1, getHeight());
        else
            graphics.fillRect(0, getHeight() / 2, getWidth(), 1);
    }

    void mouseDown(const juce::MouseEvent& event) override
    {
        lastScreenPosition = event.getScreenPosition();
    }

    void mouseDrag(const juce::MouseEvent& event) override
    {
        const auto current = event.getScreenPosition();
        const auto delta = vertical
            ? current.x - lastScreenPosition.x
            : current.y - lastScreenPosition.y;
        lastScreenPosition = current;
        if (delta != 0 && onDrag)
            onDrag(delta);
    }

    void mouseDoubleClick(const juce::MouseEvent&) override
    {
        if (onDoubleClick)
            onDoubleClick();
    }

    void mouseEnter(const juce::MouseEvent&) override
    {
        repaint();
    }

    void mouseExit(const juce::MouseEvent&) override
    {
        repaint();
    }

private:
    bool vertical = true;
    juce::Point<int> lastScreenPosition;
};

MainComponent::MainComponent(
    StudioPreferences restoredPreferences,
    std::unique_ptr<PluginCatalog> restoredCatalog,
    bool bypassThirdPartyPlugins,
    bool preserveSavedAudioSetup,
    bool checkUpdatesOnLaunch)
    : preferences(std::move(restoredPreferences)),
      pluginCatalogOwner(std::move(restoredCatalog)),
      pluginCatalog(*pluginCatalogOwner),
      safeStartPlugins(bypassThirdPartyPlugins),
      preserveStartupAudioSetup(preserveSavedAudioSetup),
      checkUpdatesAfterStartup(checkUpdatesOnLaunch)
{
    setLookAndFeel(&theme);
    setOpaque(true);
    setWantsKeyboardFocus(true);
    addKeyListener(this);
    updateService.addListener(this);
    latestUpdateSnapshot = updateService.snapshot();

    brandLogo = juce::Drawable::createFromImageData(
        studio_brand::studioduoicon_svg,
        static_cast<std::size_t>(studio_brand::studioduoicon_svgSize));
    addAndMakeVisible(logoButton);
    logoButton.setTitle("Main menu");
    logoButton.setTooltip(
        "Return to the Studio Duo startup menu");
    logoButton.onClick = [this]
    {
        requestStartupHub();
    };
    exportInputBlocker.setInterceptsMouseClicks(true, true);
    exportInputBlocker.setWantsKeyboardFocus(true);
    addChildComponent(exportInputBlocker);
    addChildComponent(startupHub);

    leftPanelResizer = std::make_unique<PanelResizer>(true);
    leftPanelResizer->onDrag = [this](int delta)
    {
        setLeftPanelCollapsed(delta < 0);
    };
    leftPanelResizer->onDoubleClick = [this]
    {
        setLeftPanelCollapsed(!leftPanelCollapsed);
    };
    addAndMakeVisible(*leftPanelResizer);

    inspectorPanelResizer = std::make_unique<PanelResizer>(true);
    inspectorPanelResizer->onDrag = [this](int delta)
    {
        setInspectorPanelVisible(delta < 0);
    };
    inspectorPanelResizer->onDoubleClick = [this]
    {
        setInspectorPanelVisible(inspectorPanelWidth == 0);
    };
    addAndMakeVisible(*inspectorPanelResizer);

    mixerPanelResizer = std::make_unique<PanelResizer>(false);
    mixerPanelResizer->onDrag = [this](int delta)
    {
        setMixerPanelVisible(delta < 0);
    };
    mixerPanelResizer->onDoubleClick = [this]
    {
        setMixerPanelVisible(mixerPanelHeight == 0);
    };
    addAndMakeVisible(*mixerPanelResizer);

    const auto configureButton = [this](juce::Button& button, const juce::String& tooltip)
    {
        addAndMakeVisible(button);
        button.setTooltip(tooltip);
        button.setWantsKeyboardFocus(true);
        button.addKeyListener(this);
    };

    configureButton(newButton, "Create a new project");
    configureButton(openButton, "Open a .studioduo project, Studio One .song, or .dawproject export");
    configureButton(saveButton, "Save (Command/Ctrl+S); Save As (Command/Ctrl+Shift+S or Shift-click)");
    configureButton(
        exportButton,
        "Import from Studio One, export audio, or use mastering and DAWproject tools");
    configureButton(
        settingsButton,
        "Configure audio, MIDI, and automatic updates");
    configureButton(
        helpButton,
        "Open Studio Duo help and documentation");
    helpButton.setWantsKeyboardFocus(true);
    configureButton(undoButton, "Undo (Command/Ctrl+Z)");
    configureButton(redoButton, "Redo (Command/Ctrl+Shift+Z)");
    configureButton(playButton, "Play or pause (Space)");
    configureButton(stopButton, "Stop playback; recordings stop at the current position");
    configureButton(
        recordButton,
        "Record armed audio, MIDI, and instrument tracks");
    configureButton(loopButton, "Enable or disable the configured loop");
    loopButton.setClickingTogglesState(true);
    loopButton.setColour(juce::TextButton::buttonOnColourId, juce::Colour(StudioColours::raised));
    loopButton.setColour(juce::TextButton::textColourOnId, juce::Colour(StudioColours::orange));
    configureButton(loopRangeButton, "Configure loop start and end: seconds, musical positions, or markers");
    configureButton(metronomeButton, "Toggle the metronome");
    metronomeButton.setClickingTogglesState(true);
    metronomeButton.setColour(
        juce::TextButton::buttonOnColourId,
        juce::Colour(StudioColours::raised));
    metronomeButton.setColour(
        juce::TextButton::textColourOnId,
        juce::Colour(StudioColours::orange));
    configureButton(addTrackButton, "Add an audio, instrument, MIDI, aux, bus, folder, VCA, or control-room track");
    configureButton(addBusButton, "Add a stereo bus track");
    configureButton(importButton, "Import WAV, AIFF, FLAC, or MP3 audio");
    configureButton(duplicateTrackButton, "Duplicate the selected track and its edits");
    configureButton(deleteTrackButton, "Delete the selected track");
    configureButton(
        trackingButton,
        "Add or edit markers, song sections, tempo, meter, punch, count-in, and click routing");
    configureButton(automationButton, "Edit and record mixer and plugin automation");
    configureButton(
        newMidiClipButton,
        "Create an ordinary editable MIDI clip at the playhead (Command/Ctrl+Shift+N)");
    addTrackButton.setVisibleLabel("Add Track");
    addBusButton.setVisibleLabel("Add Bus Track");
    importButton.setVisibleLabel("Import Audio");
    duplicateTrackButton.setVisibleLabel("Duplicate Track");
    deleteTrackButton.setVisibleLabel("Delete Track");
    trackingButton.setVisibleLabel("Tracking Setup");
    automationButton.setVisibleLabel("Automation");
    newMidiClipButton.setVisibleLabel("New MIDI Clip");
    for (auto* button : {
             &addTrackButton,
             &addBusButton,
             &importButton,
             &duplicateTrackButton,
             &deleteTrackButton,
             &trackingButton,
             &automationButton,
             &newMidiClipButton })
        button->setShowLabel(true);
    configureButton(sessionPanelToggleButton, "Show or hide the session tracks pane");
    configureButton(inspectorPanelToggleButton, "Show or hide the inspector");
    configureButton(mixerPanelToggleButton, "Show or hide the mixer");
    sessionPanelToggleButton.setVisibleLabel("Tracks");
    inspectorPanelToggleButton.setVisibleLabel("Inspect");
    mixerPanelToggleButton.setVisibleLabel("Mixer");
    for (auto* button : {
             &sessionPanelToggleButton,
             &inspectorPanelToggleButton,
             &mixerPanelToggleButton })
    {
        button->setShowLabel(true);
        button->setClickingTogglesState(true);
        button->setColour(
            juce::TextButton::buttonColourId,
            juce::Colour(StudioColours::transport));
        button->setColour(
            juce::TextButton::buttonOnColourId,
            juce::Colour(StudioColours::transportRaised));
        button->setColour(
            juce::TextButton::textColourOnId,
            juce::Colour(StudioColours::text));
    }
    configureButton(muteButton, "Mute selected track");
    configureButton(soloButton, "Solo selected track");
    configureButton(
        armButton,
        "Arm audio tracks for recording or MIDI and instrument tracks for live input");
    configureButton(trackColourButton, "Change selected track colour");
    configureButton(clipEffectsButton, "Apply an effects rack to the selected clip or part of it");
    clipEffectsButton.onClick = [this] { showClipEffects(selectedClipId); };
    trackColourButton.setTitle("Track colour");
    trackColourButton.setDescription(
        "Change selected track colour");
    configureButton(stereoInputButton, "Capture this input and the following input as stereo");
    configureButton(monitorButton, "Monitor the selected track input through Studio Duo");
    configureButton(splitClipButton, "Split the selected clip at the playhead");
    configureButton(deleteClipButton, "Delete the selected clip");
    configureButton(trimClipStartButton, "Trim selected clip start to playhead ([)");
    configureButton(trimClipEndButton, "Trim selected clip end to playhead (])");
    configureButton(automationViewButton, "Show or hide all timeline automation lanes (A)");
    configureButton(stretchToolButton, "Stretch clip ends while preserving pitch; Alt-drag slips the source");
    configureButton(runMacroButton, "Run the selected workflow macro; configure macros in Settings > Workflow");
    addAndMakeVisible(macroSelector);
    macroSelector.setTitle("Workflow macro to run");
    macroSelector.setWantsKeyboardFocus(true);
    macroSelector.setTextWhenNothingSelected("Choose macro");
    macroSelector.onChange = [this]
    {
        auto settings = preferences.workspaceSettings();
        settings.selectedMacroId = macroSelector.getSelectedId();
        if (const auto result = preferences.setWorkspaceSettings(settings); result.failed())
        {
            const auto& saved = preferences.workspaceSettings();
            macroSelector.setSelectedId(saved.selectedMacroId != 0 ? saved.selectedMacroId
                : saved.macros.empty() ? 0 : saved.macros.front().commandId, juce::dontSendNotification);
            setStatus(result.getErrorMessage(), true);
        }
        updateWorkspaceShortcutLabels();
    };
    runMacroButton.onClick = [this]
    {
        if (macroSelector.getSelectedId() != 0)
            executeWorkspaceCommand(macroSelector.getSelectedId());
    };
    automationViewButton.setClickingTogglesState(true);
    stretchToolButton.setClickingTogglesState(true);
    automationViewButton.onClick = [this] { timeline.setAutomationVisible(automationViewButton.getToggleState()); };
    stretchToolButton.onClick = [this] { timeline.setStretchToolEnabled(stretchToolButton.getToggleState()); };
    configureButton(zoomOutButton, "Zoom timeline out (Command/Ctrl+-)");
    configureButton(zoomResetButton, "Reset timeline zoom (Command/Ctrl+0)");
    configureButton(zoomInButton, "Zoom timeline in (Command/Ctrl++)");
    configureButton(
        snapButton,
        "Snap clip, marker, and section edits to the selected grid");
    snapButton.setClickingTogglesState(true);
    snapButton.setToggleState(
        true,
        juce::dontSendNotification);
    snapButton.setColour(
        juce::TextButton::buttonOnColourId,
        juce::Colour(StudioColours::transportRaised));
    snapButton.setColour(
        juce::TextButton::textColourOnId,
        juce::Colour(StudioColours::orange));
    snapButton.onClick = [this]
    {
        timeline.setSnapEnabled(
            snapButton.getToggleState());
    };
    addAndMakeVisible(editGridSelector);
    editGridSelector.setTitle("Timeline edit grid");
    editGridSelector.addItem("1/4", 1);
    editGridSelector.addItem("1/8", 2);
    editGridSelector.addItem("1/16", 3);
    editGridSelector.addItem("1/32", 4);
    editGridSelector.setSelectedId(
        3,
        juce::dontSendNotification);
    editGridSelector.setTooltip(
        "Set the snap grid for clip, marker, and section edits");
    editGridSelector.onChange = [this]
    {
        const std::array grids {
            1.0,
            0.5,
            0.25,
            0.125
        };
        const auto index =
            editGridSelector.getSelectedId() - 1;
        if (index >= 0
            && index < static_cast<int>(grids.size()))
            timeline.setEditGridBeats(
                grids[static_cast<std::size_t>(index)]);
    };

    newButton.onClick = [this] { createNewProject(); };
    openButton.onClick = [this] { beginOpenProject(); };
    saveButton.onClick = [this]
    {
        beginSaveProject(juce::ModifierKeys::getCurrentModifiers().isShiftDown());
    };
    exportButton.onClick = [this] { showExportMenu(); };
    settingsButton.onClick = [this] { showSettings(); };
    helpButton.onClick = [this] { showHelpMenu(); };
    startupHub.onNewSong = [this]
    {
        createNewProject();
    };
    startupHub.onOpenExisting = [this]
    {
        beginOpenProject();
    };
    startupHub.onImportStudioOne = [this]
    {
        beginImportStudioOne();
    };
    startupHub.onCreateFromTemplate =
        [this](const auto& templateId)
        {
            createProjectFromTemplate(
                templateId);
        };
    startupHub.onOpenRecent =
        [this](const auto& package)
        {
            return openProjectFrom(package);
        };
    undoButton.onClick = [this] { undo(); };
    redoButton.onClick = [this] { redo(); };
    playButton.onClick = [this] { togglePlayback(); };
    stopButton.onClick = [this] { stopTransportAndRecording(); };
    recordButton.onClick = [this] { toggleRecording(); };
    addTrackButton.onClick = [this] { showAddTrackMenu(); };
    addBusButton.onClick = [this] { addBusTrack(); };
    importButton.onClick = [this] { beginImportAudio(); };
    duplicateTrackButton.onClick = [this] { duplicateSelectedTrack(); };
    deleteTrackButton.onClick = [this] { deleteSelectedTrack(); };
    trackingButton.onClick = [this] { showTrackingMenu(); };
    automationButton.onClick = [this] { showAutomationPanel(); };
    newMidiClipButton.onClick = [this]
    {
        createMidiClip(selectedTrackId, audioEngine.positionSeconds());
    };
    sessionPanelToggleButton.onClick = [this]
    {
        setLeftPanelCollapsed(!leftPanelCollapsed);
    };
    inspectorPanelToggleButton.onClick = [this]
    {
        setInspectorPanelVisible(inspectorPanelWidth == 0);
    };
    mixerPanelToggleButton.onClick = [this]
    {
        setMixerPanelVisible(mixerPanelHeight == 0);
    };
    inspectorPanelToggleButton.setToggleState(
        true,
        juce::dontSendNotification);
    mixerPanelToggleButton.setToggleState(
        true,
        juce::dontSendNotification);
    sessionPanelToggleButton.setToggleState(
        true,
        juce::dontSendNotification);
    muteButton.onClick = [this]
    {
        const auto* track = project.findTrack(selectedTrackId);
        if (track == nullptr)
            return;
        const auto before = TrackMixState::fromTrack(*track);
        auto after = before;
        after.muted = !after.muted;
        if (track->automationArmed
            && track->automationMode == AutomationMode::preview
            && track->type != TrackType::vca)
        {
            AutomationTarget target;
            target.type = AutomationTargetType::trackMute;
            target.trackId = track->id;
            const auto position = audioEngine.positionSeconds();
            recordAutomationGesture(
                target,
                "Track mute",
                position,
                position,
                before.muted ? 1.0 : 0.0,
                after.muted ? 1.0 : 0.0);
            return;
        }
        if (perform(std::make_unique<SetTrackMixCommand>(
                track->id,
                before,
                after)))
        {
            if (track->type == TrackType::vca)
                return;
            AutomationTarget target;
            target.type = AutomationTargetType::trackMute;
            target.trackId = track->id;
            const auto position = audioEngine.positionSeconds();
            recordAutomationGesture(
                target,
                "Track mute",
                position,
                position,
                before.muted ? 1.0 : 0.0,
                after.muted ? 1.0 : 0.0);
        }
    };
    soloButton.onClick = [this]
    {
        toggleExclusiveSolo(selectedTrackId);
    };
    armButton.onClick = [this]
    {
        changeSelectedTrackState([](auto& state) { state.armed = !state.armed; });
    };
    trackColourButton.onClick = [this] { showTrackColourMenu(); };
    stereoInputButton.onClick = [this]
    {
        changeSelectedTrackState([](auto& state) { state.stereoInput = !state.stereoInput; });
    };
    monitorButton.onClick = [this]
    {
        changeSelectedTrackState([](auto& state) { state.inputMonitoring = !state.inputMonitoring; });
    };
    splitClipButton.onClick = [this] { splitSelectedClip(); };
    deleteClipButton.onClick = [this] { deleteSelectedClip(); };
    trimClipStartButton.onClick = [this] { trimSelectedClipStartToPlayhead(); };
    trimClipEndButton.onClick = [this] { trimSelectedClipEndToPlayhead(); };
    zoomOutButton.onClick = [this] { zoomTimeline(1.0 / 1.25); };
    zoomResetButton.onClick = [this] { zoomTimeline(1.0, true); };
    zoomInButton.onClick = [this] { zoomTimeline(1.25); };

    loopButton.setToggleState(project.loopEnabled, juce::dontSendNotification);
    loopButton.onClick = [this]
    {
        applyLoopSettings({
            loopButton.getToggleState(), project.loopStartSeconds, project.loopEndSeconds
        });
    };
    loopRangeButton.onClick = [this] { showLoopSettings(); };

    metronomeButton.setToggleState(project.metronomeEnabled, juce::dontSendNotification);
    metronomeButton.onClick = [this]
    {
        changeTransportState([this](auto& state)
        {
            state.metronomeEnabled = metronomeButton.getToggleState();
        });
    };
    for (auto* button : {
             &stopButton,
             &playButton,
             &recordButton,
             &loopButton,
             &loopRangeButton,
             &metronomeButton })
        button->setColour(
            juce::TextButton::buttonColourId,
            juce::Colour(StudioColours::transportRaised));
    loopButton.setColour(
        juce::TextButton::buttonOnColourId,
        juce::Colour(StudioColours::transportRaised));
    metronomeButton.setColour(
        juce::TextButton::buttonOnColourId,
        juce::Colour(StudioColours::transportRaised));

    addAndMakeVisible(projectLabel);
    projectLabel.setFont(juce::Font(juce::FontOptions(18.0f, juce::Font::bold)));
    projectLabel.setJustificationType(juce::Justification::centredLeft);
    projectLabel.onRename = [this](const juce::String& name)
    {
        perform(std::make_unique<RenameProjectCommand>(name));
    };

    addAndMakeVisible(positionLabel);
    positionLabel.setFont(juce::Font(juce::FontOptions(15.0f, juce::Font::bold)));
    positionLabel.setJustificationType(juce::Justification::centred);
    positionLabel.setColour(
        juce::Label::textColourId,
        juce::Colour(StudioColours::text));

    addAndMakeVisible(tempoLabel);
    tempoLabel.setText("BPM", juce::dontSendNotification);
    tempoLabel.setColour(juce::Label::textColourId, juce::Colour(StudioColours::secondaryText));
    tempoLabel.setJustificationType(juce::Justification::centred);

    addAndMakeVisible(meterLabel);
    meterLabel.setText("4 / 4", juce::dontSendNotification);
    meterLabel.setColour(
        juce::Label::textColourId,
        juce::Colour(StudioColours::text));
    meterLabel.setFont(
        juce::Font(juce::FontOptions(12.0f, juce::Font::bold)));
    meterLabel.setJustificationType(
        juce::Justification::centred);

    addAndMakeVisible(tempoSlider);
    tempoSlider.setTitle("Project tempo");
    tempoSlider.setSliderStyle(juce::Slider::LinearBar);
    tempoSlider.setTextBoxStyle(juce::Slider::TextBoxLeft, false, 54, 24);
    tempoSlider.setRange(20.0, 400.0, 1.0);
    tempoSlider.setValue(project.tempo, juce::dontSendNotification);
    tempoSlider.setDoubleClickReturnValue(true, 120.0);
    tempoSlider.onDragStart = [this]
    {
        tempoEditStart = ProjectTransportState::fromProject(project);
        tempoEditActive = true;
    };
    tempoSlider.onValueChange = [this]
    {
        const auto applyTempo = [this](ProjectTransportState& state)
        {
            state.tempo = tempoSlider.getValue();
            if (!state.tempoChanges.empty()
                && state.tempoChanges.front().timeSeconds <= 0.0001)
                state.tempoChanges.front().bpm = state.tempo;
        };

        if (tempoEditActive)
        {
            auto preview = ProjectTransportState::fromProject(project);
            applyTempo(preview);
            project.tempo = preview.tempo;
            project.tempoChanges = std::move(preview.tempoChanges);
            projectChanged(false, false);
            return;
        }

        changeTransportState(applyTempo);
    };
    tempoSlider.onDragEnd = [this]
    {
        if (!tempoEditActive)
            return;
        tempoEditActive = false;
        const auto after = ProjectTransportState::fromProject(project);
        perform(std::make_unique<SetProjectTransportCommand>(tempoEditStart, after));
    };
    tempoSlider.addKeyListener(this);

    addAndMakeVisible(inspectorName);
    inspectorName.setFont(juce::Font(juce::FontOptions(17.0f, juce::Font::bold)));
    inspectorName.setEditable(false, true, false);
    inspectorName.setTooltip("Double-click to rename the selected audio track");
    inspectorName.onTextChange = [this]
    {
        if (updatingTrackName || selectedClipId.isNotEmpty())
            return;

        const auto* track = project.findTrack(selectedTrackId);
        if (track == nullptr || track->type == TrackType::master)
            return;

        const auto replacement = inspectorName.getText().trim();
        if (replacement.isEmpty())
        {
            updatingTrackName = true;
            inspectorName.setText(track->name, juce::dontSendNotification);
            updatingTrackName = false;
            setStatus("A track name cannot be empty.", true);
            return;
        }
        if (replacement == track->name)
            return;

        perform(std::make_unique<RenameTrackCommand>(track->id, replacement));
    };
    addAndMakeVisible(inspectorDetails);
    inspectorDetails.setColour(juce::Label::textColourId, juce::Colour(StudioColours::secondaryText));

    addAndMakeVisible(inputLabel);
    inputLabel.setText("INPUT", juce::dontSendNotification);
    inputLabel.setColour(juce::Label::textColourId, juce::Colour(StudioColours::secondaryText));
    addAndMakeVisible(inputSelector);
    inputSelector.setTitle("Track hardware input");
    inputSelector.setTooltip(
        "Select an input channel from the active audio device; "
        "change devices in Settings");
    inputSelector.onChange = [this]
    {
        if (updatingInputControls || inputSelector.getSelectedItemIndex() < 0)
            return;

        const auto* track = project.findTrack(selectedTrackId);
        if (track == nullptr || track->type != TrackType::audio)
            return;

        const auto before = TrackMixState::fromTrack(*track);
        auto after = before;
        after.inputChannel = inputSelector.getSelectedItemIndex();
        perform(std::make_unique<SetTrackMixCommand>(
            track->id,
            before,
            after));
    };

    addAndMakeVisible(outputLabel);
    outputLabel.setText("OUTPUT", juce::dontSendNotification);
    outputLabel.setColour(juce::Label::textColourId,
                          juce::Colour(StudioColours::secondaryText));
    addAndMakeVisible(outputSelector);
    outputSelector.setTitle("Track main output");
    outputSelector.setTooltip("Route this track through a bus or directly to the master");
    outputSelector.onChange = [this]
    {
        const auto index = outputSelector.getSelectedItemIndex();
        if (updatingOutputControls
            || index < 0
            || index >= static_cast<int>(outputTrackIds.size()))
            return;

        const auto* track = project.findTrack(selectedTrackId);
        if (track == nullptr
            || track->type == TrackType::master
            || track->parentTrackId.isNotEmpty())
            return;
        const auto& destinationId = outputTrackIds[static_cast<std::size_t>(index)];
        if (track->outputTrackId == destinationId)
            return;
        perform(std::make_unique<SetTrackOutputCommand>(track->id, destinationId));
    };

    addAndMakeVisible(volumeLabel);
    volumeLabel.setText("VOLUME", juce::dontSendNotification);
    volumeLabel.setColour(juce::Label::textColourId, juce::Colour(StudioColours::secondaryText));
    addAndMakeVisible(panLabel);
    panLabel.setText("PAN", juce::dontSendNotification);
    panLabel.setColour(juce::Label::textColourId, juce::Colour(StudioColours::secondaryText));

    const auto configureInspectorSlider = [this](juce::Slider& slider,
                                                 double minimum,
                                                 double maximum,
                                                 double interval)
    {
        addAndMakeVisible(slider);
        slider.setSliderStyle(juce::Slider::LinearHorizontal);
        slider.setTextBoxStyle(juce::Slider::TextBoxRight, false, 60, 24);
        slider.setRange(minimum, maximum, interval);
        slider.addKeyListener(this);
    };
    configureInspectorSlider(volumeSlider, -60.0, 12.0, 0.1);
    volumeSlider.setTitle("Track volume in decibels");
    volumeSlider.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
    volumeSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 76, 24);
    volumeSlider.setDoubleClickReturnValue(true, 0.0);
    volumeSlider.setNumDecimalPlacesToDisplay(1);
    volumeSlider.textFromValueFunction = [](double value)
    {
        return formatDecibels(value);
    };
    volumeSlider.valueFromTextFunction = [](const juce::String& text)
    {
        return static_cast<double>(
            parseTrackDecibels(text).value_or(0.0f));
    };
    configureInspectorSlider(panSlider, -1.0, 1.0, 0.01);
    panSlider.setTitle("Track pan");
    panSlider.setSliderStyle(juce::Slider::LinearHorizontal);
    panSlider.setTextBoxStyle(juce::Slider::TextBoxBelow, false, 76, 24);
    panSlider.setDoubleClickReturnValue(true, 0.0);
    panSlider.textFromValueFunction = [](double value)
    {
        if (std::abs(value) < 0.005)
            return juce::String("Center");
        return juce::String(static_cast<int>(std::round(std::abs(value) * 100.0)))
            + (value < 0.0 ? "% L" : "% R");
    };
    panSlider.valueFromTextFunction = [](const juce::String& text)
    {
        const auto value = juce::jlimit(0.0, 100.0, static_cast<double>(text.getFloatValue())) / 100.0;
        return text.containsIgnoreCase("L") ? -value
                                            : text.containsIgnoreCase("R") ? value : 0.0;
    };

    volumeSlider.onDragStart = [this]
    {
        if (auto* track = project.findTrack(selectedTrackId))
        {
            inspectorVolumeGestureActive = true;
            volumeSlider.getProperties().set("start", track->volumeDecibels);
            AutomationTarget target;
            target.type = volumeAutomationType(*track);
            target.trackId = track->id;
            beginAutomationGesture(
                std::move(target),
                track->type == TrackType::vca
                    ? "VCA volume"
                    : "Track volume",
                normalizedDecibels(track->volumeDecibels));
        }
    };
    volumeSlider.onValueChange = [this]
    {
        if (auto* track = project.findTrack(selectedTrackId))
        {
            const auto previous = track->volumeDecibels;
            track->volumeDecibels = static_cast<float>(volumeSlider.getValue());
            if (inspectorVolumeGestureActive)
            {
                projectChanged(false, false);
                return;
            }
            if (track->automationArmed
                && track->automationMode == AutomationMode::preview)
            {
                projectChanged(false, false);
                AutomationTarget target;
                target.type = volumeAutomationType(*track);
                target.trackId = track->id;
                beginAutomationGesture(
                    target,
                    track->type == TrackType::vca
                        ? "VCA volume"
                        : "Track volume",
                    normalizedDecibels(previous));
                endAutomationGesture(
                    target,
                    track->type == TrackType::vca
                        ? "VCA volume"
                        : "Track volume",
                    normalizedDecibels(track->volumeDecibels));
                track->volumeDecibels = previous;
                projectChanged(false, false);
                return;
            }
            auto before = TrackMixState::fromTrack(*track);
            before.volumeDecibels = previous;
            const auto after = TrackMixState::fromTrack(*track);
            if (!perform(std::make_unique<SetTrackMixCommand>(
                    track->id,
                    before,
                    after)))
                return;
            AutomationTarget target;
            target.type = volumeAutomationType(*track);
            target.trackId = track->id;
            beginAutomationGesture(
                target,
                track->type == TrackType::vca
                    ? "VCA volume"
                    : "Track volume",
                normalizedDecibels(previous));
            endAutomationGesture(
                target,
                track->type == TrackType::vca
                    ? "VCA volume"
                    : "Track volume",
                normalizedDecibels(track->volumeDecibels));
        }
    };
    volumeSlider.onDragEnd = [this]
    {
        inspectorVolumeGestureActive = false;
        auto* track = project.findTrack(selectedTrackId);
        if (track == nullptr)
            return;

        auto before = TrackMixState::fromTrack(*track);
        before.volumeDecibels = static_cast<float>(
            static_cast<double>(volumeSlider.getProperties().getWithDefault("start",
                                                                            track->volumeDecibels)));
        const auto after = TrackMixState::fromTrack(*track);
        if (track->automationArmed
            && track->automationMode == AutomationMode::preview)
        {
            AutomationTarget target;
            target.type = volumeAutomationType(*track);
            target.trackId = track->id;
            endAutomationGesture(
                target,
                track->type == TrackType::vca
                    ? "VCA volume"
                    : "Track volume",
                normalizedDecibels(after.volumeDecibels));
            track->volumeDecibels = before.volumeDecibels;
            projectChanged(false, false);
            return;
        }
        if (perform(std::make_unique<SetTrackMixCommand>(
                track->id,
                before,
                after)))
        {
            AutomationTarget target;
            target.type = volumeAutomationType(*track);
            target.trackId = track->id;
            endAutomationGesture(
                target,
                track->type == TrackType::vca
                    ? "VCA volume"
                    : "Track volume",
                normalizedDecibels(after.volumeDecibels));
        }
        else
            activeAutomationGesture.reset();
    };

    panSlider.onDragStart = [this]
    {
        if (auto* track = project.findTrack(selectedTrackId))
        {
            inspectorPanGestureActive = true;
            panSlider.getProperties().set("start", track->pan);
            AutomationTarget target;
            target.type = AutomationTargetType::trackPan;
            target.trackId = track->id;
            beginAutomationGesture(
                std::move(target),
                "Track pan",
                (track->pan + 1.0) * 0.5);
        }
    };
    panSlider.onValueChange = [this]
    {
        if (auto* track = project.findTrack(selectedTrackId))
        {
            const auto previous = track->pan;
            track->pan = static_cast<float>(panSlider.getValue());
            if (inspectorPanGestureActive)
            {
                projectChanged(false);
                return;
            }
            if (track->automationArmed
                && track->automationMode == AutomationMode::preview)
            {
                projectChanged(false, false);
                AutomationTarget target;
                target.type = AutomationTargetType::trackPan;
                target.trackId = track->id;
                beginAutomationGesture(
                    target,
                    "Track pan",
                    (previous + 1.0) * 0.5);
                endAutomationGesture(
                    target,
                    "Track pan",
                    (track->pan + 1.0) * 0.5);
                track->pan = previous;
                projectChanged(false, false);
                return;
            }
            auto before = TrackMixState::fromTrack(*track);
            before.pan = previous;
            const auto after = TrackMixState::fromTrack(*track);
            if (!perform(std::make_unique<SetTrackMixCommand>(
                    track->id,
                    before,
                    after)))
                return;
            AutomationTarget target;
            target.type = AutomationTargetType::trackPan;
            target.trackId = track->id;
            beginAutomationGesture(
                target,
                "Track pan",
                (previous + 1.0) * 0.5);
            endAutomationGesture(
                target,
                "Track pan",
                (track->pan + 1.0) * 0.5);
        }
    };
    panSlider.onDragEnd = [this]
    {
        inspectorPanGestureActive = false;
        auto* track = project.findTrack(selectedTrackId);
        if (track == nullptr)
            return;

        auto before = TrackMixState::fromTrack(*track);
        before.pan = static_cast<float>(
            static_cast<double>(panSlider.getProperties().getWithDefault("start", track->pan)));
        const auto after = TrackMixState::fromTrack(*track);
        if (track->automationArmed
            && track->automationMode == AutomationMode::preview)
        {
            AutomationTarget target;
            target.type = AutomationTargetType::trackPan;
            target.trackId = track->id;
            endAutomationGesture(
                target,
                "Track pan",
                (after.pan + 1.0) * 0.5);
            track->pan = before.pan;
            projectChanged(false, false);
            return;
        }
        if (perform(std::make_unique<SetTrackMixCommand>(
                track->id,
                before,
                after)))
        {
            AutomationTarget target;
            target.type = AutomationTargetType::trackPan;
            target.trackId = track->id;
            endAutomationGesture(
                target,
                "Track pan",
                (after.pan + 1.0) * 0.5);
        }
        else
            activeAutomationGesture.reset();
    };

    timelineViewport.setViewedComponent(&timeline, false);
    timelineViewport.setScrollBarsShown(true, true);
    timelineViewport.setWantsKeyboardFocus(false);
    timelineViewport.addKeyListener(this);
    addAndMakeVisible(timelineViewport);
    timeline.addKeyListener(this);
    timeline.setProject(&project);
    timeline.onTrackSelected = [this](const auto& trackId) { selectTrack(trackId); };
    timeline.onEditTrack = [this](const auto& trackId, auto targetArea)
    {
        selectTrack(trackId);
        showTrackQuickEditor(trackId, targetArea);
    };
    timeline.onTrackMute = [this](const auto& trackId)
    {
        selectTrack(trackId);
        changeSelectedTrackState([](auto& state) { state.muted = !state.muted; });
    };
    timeline.onTrackSolo = [this](const auto& trackId)
    {
        selectTrack(trackId);
        toggleExclusiveSolo(trackId);
    };
    timeline.onTrackArm = [this](const auto& trackId)
    {
        selectTrack(trackId);
        changeSelectedTrackState([](auto& state) { state.armed = !state.armed; });
    };
    timeline.onTrackMonitor = [this](const auto& trackId)
    {
        selectTrack(trackId);
        changeSelectedTrackState([](auto& state) { state.inputMonitoring = !state.inputMonitoring; });
    };
    timeline.onInputMenuRequested = [this](
        const auto& trackId,
        auto targetArea)
    {
        showTrackInputMenu(trackId, targetArea);
    };
    timeline.onToggleTrackVersions = [this](const auto& trackId)
    {
        selectTrack(trackId);
        changeSelectedTrackState([](auto& state)
        {
            state.versionsCollapsed = !state.versionsCollapsed;
        });
    };
    timeline.onDuplicateTrack = [this](const auto& trackId)
    {
        selectTrack(trackId);
        duplicateSelectedTrack();
    };
    timeline.onDeleteTrack = [this](const auto& trackId)
    {
        selectTrack(trackId);
        deleteSelectedTrack();
    };
    timeline.onAddTrack = [this] { addAudioTrack(); };
    timeline.onToggleTrackActive = [this](const auto& trackId)
    {
        changeTrackLifecycle(trackId, [](auto& state) { state.active = !state.active; });
    };
    timeline.onHideTrack = [this](const auto& trackId)
    {
        changeTrackLifecycle(trackId, [](auto& state) { state.hidden = true; });
    };
    timeline.onShowHiddenTracks = [this] { showHiddenTracks(); };
    timeline.onToggleFolderCollapsed = [this](const auto& trackId)
    {
        changeTrackLifecycle(trackId, [](auto& state) { state.folderCollapsed = !state.folderCollapsed; });
    };
    timeline.onGroupTracks = [this](bool busFolder) { groupSelectedTracks(busFolder); };
    timeline.onFreezeTrack = [this](const auto& id) { freezeTrack(id); };
    timeline.onUnfreezeTrack = [this](const auto& id) { unfreezeTrack(id); };
    timeline.onClipEffects = [this](const auto& id) { showClipEffects(id); };
    timeline.onBounceClips = [this](bool inPlace) { bounceSelectedClips(inPlace); };
    timeline.onLayoutChanged = [this]
    {
        automationViewButton.setToggleState(timeline.isAutomationVisible(), juce::dontSendNotification);
        updateTimelineSize();
    };
    timeline.onCommandKey = [this](const auto& key) { return handleWorkspaceKey(key); };
    timeline.onShortcutDescription = [this](auto id) { return workspaceShortcutDescription(id); };
    timeline.onAutomationEditorRequested = [this] { showAutomationPanel(); };
    timeline.onClipSlipped = [this](const auto& clipId, double delta, bool clamp) { return slipClip(clipId, delta, clamp); };
    timeline.onClipStretched = [this](const auto& clipId, double duration) { return stretchClip(clipId, duration); };
    timeline.onClipSelected = [this](const auto& trackId, const auto& clipId)
    {
        selectClip(trackId, clipId);
    };
    timeline.onCreateMidiClip = [this](
                                    const auto& trackId,
                                    double startSeconds)
    {
        createMidiClip(trackId, startSeconds);
    };
    timeline.onClipMoved = [this](const auto& clipId, const auto& destinationTrackId, double start)
    {
        moveClip(clipId, destinationTrackId, start);
    };
    timeline.onClipTrimmed = [this](const auto& clipId,
                                    double start,
                                    double sourceOffset,
                                    double duration)
    {
        trimClip(clipId, start, sourceOffset, duration);
    };
    timeline.onSeek = [this](double seconds)
    {
        if (hasActiveRecordingTargets() || audioEngine.isRecording())
        {
            setStatus("Stop recording before moving the playhead.", true);
            return;
        }
        const auto resume = audioEngine.isPlaying();
        audioEngine.pause();
        if (!audioEngine.resetPluginProcessing())
        {
            if (resume)
                audioEngine.play();
            setStatus("Could not reset plugin pipelines before seeking.", true);
            return;
        }
        audioEngine.seekSeconds(seconds);
        timeline.setPlayheadSeconds(seconds);
        if (resume)
            audioEngine.play();
        setStatus("Playhead moved. Plugin pipelines reset.");
    };
    timeline.onZoomRequested = [this](double factor, double focalSeconds)
    {
        zoomTimeline(factor, false, focalSeconds);
    };
    timeline.onAddMarkerRequested = [this](double position)
    {
        promptProjectMarker(position);
    };
    timeline.onEditMarkerRequested = [this](const auto& markerId)
    {
        promptProjectMarker(0.0, markerId);
    };
    timeline.onRemoveMarkerRequested = [this](const auto& markerId)
    {
        removeProjectMarker(markerId);
    };
    timeline.onMoveMarkerRequested = [this](
        const auto& markerId,
        double position)
    {
        moveProjectMarker(markerId, position);
    };
    timeline.onAddSectionRequested = [this](double position)
    {
        promptSongSection(position);
    };
    timeline.onEditSectionRequested = [this](const auto& sectionId)
    {
        promptSongSection(0.0, sectionId);
    };
    timeline.onRemoveSectionRequested = [this](const auto& sectionId)
    {
        removeSongSection(sectionId);
    };
    timeline.onConfigureSectionRequested = [this](const auto& sectionId)
    {
        showSectionSettings(sectionId);
    };
    timeline.onSectionRangeChanged = [this](
        const auto& sectionId,
        double startSeconds,
        double endSeconds)
    {
        setSongSectionRange(
            sectionId,
            startSeconds,
            endSeconds);
    };
    timeline.onSplitSelected = [this] { splitSelectedClip(); };
    timeline.onTrimStartSelected = [this] { trimSelectedClipStartToPlayhead(); };
    timeline.onTrimEndSelected = [this] { trimSelectedClipEndToPlayhead(); };
    timeline.onDuplicateSelected = [this] { duplicateSelectedClip(); };
    timeline.onDeleteSelected = [this] { deleteSelectedClip(); };
    timeline.onUseTake = [this](const auto& takeTrackId)
    {
        const auto* take = project.findTrack(takeTrackId);
        if (take == nullptr || take->parentTrackId.isEmpty())
            return;
        perform(std::make_unique<SetActiveTakeCommand>(take->parentTrackId,
                                                       takeTrackId));
    };
    timeline.onUseClipForComp = [this](const auto& clipId)
    {
        const auto* take = project.findTrackContainingClip(clipId);
        const auto* clip = project.findClip(clipId);
        if (take == nullptr || clip == nullptr || take->parentTrackId.isEmpty())
            return;
        const auto* parent = project.findTrack(take->parentTrackId);
        if (parent == nullptr)
            return;

        const auto* group = project.editGroupForTrack(parent->id);
        const auto reference = clip->startSeconds + clip->durationSeconds * 0.5;
        const auto parentIds = group != nullptr && group->enabled
            ? group->trackIds
            : std::vector<juce::String> { parent->id };
        std::vector<std::unique_ptr<ProjectCommand>> commands;
        for (const auto& parentId : parentIds)
        {
            const auto* compParent = project.findTrack(parentId);
            const auto* sourceClip = parentId == parent->id
                ? clip
                : studio::activeClipAt(project,
                                       parentId,
                                       reference);
            const auto* sourceTake = sourceClip != nullptr
                ? project.findTrackContainingClip(sourceClip->id)
                : nullptr;
            if (compParent == nullptr
                || sourceTake == nullptr
                || sourceTake->parentTrackId != parentId)
            {
                setStatus("Every linked parent needs a take at the comp range.", true);
                return;
            }

            CompRegion region;
            region.sourceTrackId = sourceTake->id;
            region.startSeconds = clip->startSeconds;
            region.durationSeconds = clip->durationSeconds;
            auto updated = replaceCompRegion(compParent->compRegions,
                                             std::move(region));
            commands.push_back(std::make_unique<SetCompRegionsCommand>(
                compParent->id,
                compParent->compRegions,
                std::move(updated)));
        }
        perform(std::make_unique<BatchProjectCommand>(
            commands.size() > 1 ? "Comp linked takes" : "Change comp",
            std::move(commands)));
    };
    timeline.onClearComp = [this](const auto& parentTrackId)
    {
        const auto* parent = project.findTrack(parentTrackId);
        if (parent == nullptr || parent->compRegions.empty())
            return;
        const auto* group = project.editGroupForTrack(parentTrackId);
        const auto parentIds = group != nullptr && group->enabled
            ? group->trackIds
            : std::vector<juce::String> { parentTrackId };
        std::vector<std::unique_ptr<ProjectCommand>> commands;
        for (const auto& parentId : parentIds)
        {
            const auto* compParent = project.findTrack(parentId);
            if (compParent != nullptr && !compParent->compRegions.empty())
            {
                commands.push_back(std::make_unique<SetCompRegionsCommand>(
                    parentId,
                    compParent->compRegions,
                    std::vector<CompRegion> {}));
            }
        }
        if (!commands.empty())
        {
            perform(std::make_unique<BatchProjectCommand>(
                commands.size() > 1 ? "Clear linked comps" : "Clear comp",
                std::move(commands)));
        }
    };
    timeline.onAnalyseTransients = [this](const auto& clipId)
    {
        analyseClipTransients(clipId);
    };
    timeline.onSetStretchMode = [this](const auto& clipId, auto mode)
    {
        setClipStretchMode(clipId, mode);
    };
    timeline.onSetPlaybackRate = [this](const auto& clipId, double rate)
    {
        setClipPlaybackRate(clipId, rate);
    };
    timeline.onWarpTransientToTimeline = [this](const auto& clipId, double seconds)
    {
        warpClipTransient(clipId, seconds);
    };
    timeline.onSetFadeIn = [this](const auto& clipId, double seconds)
    {
        setClipFade(clipId, seconds, true);
    };
    timeline.onSetFadeOut = [this](const auto& clipId, double seconds)
    {
        setClipFade(clipId, seconds, false);
    };
    timeline.onClipGainChanged = [this](
                                     const auto& clipId,
                                     float gainDecibels)
    {
        setClipGain(clipId, gainDecibels);
    };
    timeline.onClipFadeChanged = [this](
                                     const auto& clipId,
                                     bool fadeIn,
                                     double durationSeconds,
                                     float curve)
    {
        setClipFadeGesture(
            clipId,
            fadeIn,
            durationSeconds,
            curve);
    };
    timeline.onToggleClipMute = [this](const auto& clipId)
    {
        toggleClipMute(clipId);
    };
    timeline.onCreateCrossfade = [this](const auto& clipId)
    {
        createClipCrossfade(clipId);
    };
    timeline.onToggleClipPolarity = [this](const auto& clipId)
    {
        toggleClipPolarity(clipId);
    };
    timeline.onToggleClipReverse = [this](const auto& clipId)
    {
        toggleClipReverse(clipId);
    };
    timeline.onConsolidateClip = [this](const auto& clipId)
    {
        consolidateClip(clipId);
    };

    mixer = std::make_unique<MixerPanel>();
    mixer->setProject(&project);
    mixer->onTrackSelected = [this](const auto& trackId) { selectTrack(trackId); };
    mixer->onTrackMute = [this](const auto& trackId)
    {
        if (timeline.onTrackMute)
            timeline.onTrackMute(trackId);
    };
    mixer->onTrackSolo = [this](const auto& trackId)
    {
        if (timeline.onTrackSolo)
            timeline.onTrackSolo(trackId);
    };
    mixer->onTrackArm = [this](const auto& trackId)
    {
        if (timeline.onTrackArm)
            timeline.onTrackArm(trackId);
    };
    mixer->onTrackMonitor = [this](const auto& trackId)
    {
        if (timeline.onTrackMonitor)
            timeline.onTrackMonitor(trackId);
    };
    mixer->onInputMenuRequested = [this](
        const auto& trackId,
        auto targetArea)
    {
        showTrackInputMenu(trackId, targetArea);
    };
    mixer->onToggleTrackVersions = [this](const auto& trackId)
    {
        if (timeline.onToggleTrackVersions)
            timeline.onToggleTrackVersions(trackId);
    };
    mixer->onDuplicateTrack = [this](const auto& trackId)
    {
        if (timeline.onDuplicateTrack)
            timeline.onDuplicateTrack(trackId);
    };
    mixer->onDeleteTrack = [this](const auto& trackId)
    {
        if (timeline.onDeleteTrack)
            timeline.onDeleteTrack(trackId);
    };
    mixer->onAddInsert = [this](
                              const auto& trackId,
                              auto targetArea)
    {
        showPluginPickerForTrack(
            trackId,
            targetArea);
    };
    mixer->onAddSend = [this](
                            const auto& trackId,
                            auto targetArea)
    {
        selectTrack(trackId);
        routingPanel->setTrack(trackId);
        routingPanel->showAddRouteMenu(targetArea);
    };
    mixer->onEditTrack = [this](const auto& trackId, auto targetArea)
    {
        selectTrack(trackId);
        showTrackQuickEditor(trackId, targetArea);
    };
    mixer->onAutomationGestureStarted = [this](
                                             const auto& trackId,
                                             auto type,
                                             float value)
    {
        AutomationTarget target;
        const auto* track = project.findTrack(trackId);
        target.type = track != nullptr
                && type == AutomationTargetType::trackVolume
            ? volumeAutomationType(*track)
            : type;
        target.trackId = trackId;
        beginAutomationGesture(
            std::move(target),
            type == AutomationTargetType::trackPan
                ? "Track pan"
                : track != nullptr
                        && track->type == TrackType::vca
                    ? "VCA volume"
                    : "Track volume",
            value);
    };
    mixer->onVolumeChanged = [this](const auto& trackId, float volume)
    {
        const auto* track = project.findTrack(trackId);
        if (track == nullptr)
            return;

        const auto before = TrackMixState::fromTrack(*track);
        auto after = before;
        after.volumeDecibels = juce::jlimit(-60.0f, 12.0f, volume);
        if (track->automationArmed
            && track->automationMode == AutomationMode::preview)
        {
            AutomationTarget target;
            target.type = volumeAutomationType(*track);
            target.trackId = trackId;
            endAutomationGesture(
                target,
                track->type == TrackType::vca
                    ? "VCA volume"
                    : "Track volume",
                normalizedDecibels(after.volumeDecibels));
            return;
        }
        if (perform(std::make_unique<SetTrackMixCommand>(
                trackId,
                before,
                after)))
        {
            selectTrack(trackId);
            AutomationTarget target;
            target.type = volumeAutomationType(*track);
            target.trackId = trackId;
            endAutomationGesture(
                target,
                track->type == TrackType::vca
                    ? "VCA volume"
                    : "Track volume",
                normalizedDecibels(after.volumeDecibels));
        }
        else
            activeAutomationGesture.reset();
    };
    timeline.onTrackVolumeGestureStarted =
        [this](const auto& trackId, float volume)
    {
        if (mixer->onAutomationGestureStarted)
        {
            mixer->onAutomationGestureStarted(
                trackId,
                AutomationTargetType::trackVolume,
                static_cast<float>(
                    normalizedDecibels(volume)));
        }
    };
    timeline.onTrackVolumeChanged =
        [this](const auto& trackId, float volume)
    {
        if (mixer->onVolumeChanged)
            mixer->onVolumeChanged(trackId, volume);
    };
    mixer->onPanChanged = [this](const auto& trackId, float pan)
    {
        const auto* track = project.findTrack(trackId);
        if (track == nullptr)
            return;

        const auto before = TrackMixState::fromTrack(*track);
        auto after = before;
        after.pan = juce::jlimit(-1.0f, 1.0f, pan);
        if (track->automationArmed
            && track->automationMode == AutomationMode::preview)
        {
            AutomationTarget target;
            target.type = AutomationTargetType::trackPan;
            target.trackId = trackId;
            endAutomationGesture(
                target,
                "Track pan",
                (after.pan + 1.0) * 0.5);
            return;
        }
        if (perform(std::make_unique<SetTrackMixCommand>(
                trackId,
                before,
                after)))
        {
            selectTrack(trackId);
            AutomationTarget target;
            target.type = AutomationTargetType::trackPan;
            target.trackId = trackId;
            endAutomationGesture(
                target,
                "Track pan",
                (after.pan + 1.0) * 0.5);
        }
        else
            activeAutomationGesture.reset();
    };
    mixer->onPluginOpen = [this](
                              const auto& trackId,
                              const auto& insertId)
    {
        openPluginEditor(trackId, insertId);
    };
    mixer->onPluginEnabledChanged = [this](
                                        const auto& trackId,
                                        const auto& insertId,
                                        bool enabled)
    {
        perform(std::make_unique<SetPluginBypassCommand>(
            trackId,
            insertId,
            !enabled));
    };
    mixer->onRouteOpen = [this](
                             const auto& trackId,
                             const auto& routeId)
    {
        selectTrack(trackId);
        routingPanel->editConnection(routeId);
    };
    mixer->onRouteEnabledChanged = [this](
                                            const auto&,
                                            const auto& routeId,
                                            bool enabled)
    {
        const auto* route =
            project.findRoutingConnection(routeId);
        if (route == nullptr)
            return;
        auto after = *route;
        after.enabled = enabled;
        perform(
            std::make_unique<
                UpdateRoutingConnectionCommand>(
                *route,
                std::move(after)));
    };
    mixer->addKeyListener(this);
    addAndMakeVisible(*mixer);

    midiEditor.setProject(&project);
    midiEditor.setSelection(selectedTrackId, selectedClipId);
    midiEditor.onClipEdited = [this](
                                  const auto& trackId,
                                  const auto& before,
                                  const auto& after,
                                  const auto& commandName)
    {
        editMidiClip(trackId, before, after, commandName);
    };
    midiEditor.onCaptureRetrospective = [this]
    {
        captureRetrospectiveMidi();
    };
    midiEditor.onImportDrumMap = [this] { importDrumMap(); };
    midiEditor.onEditDrumMapEntry = [this](int pitch)
    {
        editDrumMapEntry(pitch);
    };
    midiEditor.onHumanize = [this] { humanizeSelectedMidiClip(); };
    midiEditor.onApplyRoutingTemplate = [this](const auto& templateId)
    {
        applyMidiRoutingTemplate(templateId);
    };
    midiEditor.onClose = [this] { selectTrack(selectedTrackId); };
    auto& drumPads = midiEditor.drumPerformance();
    drumPads.onSoundPresetChanged = [this](const auto& trackId, int preset)
    {
        return changeDrumSoundPreset(trackId, preset);
    };
    drumPads.onTuneKitRequested = [this](const auto& trackId, int note)
    {
        showDrumKitTuning(trackId, note);
    };
    drumPads.onMidiMessage = [this](const auto& trackId, const auto& message)
    {
        if (currentAudioDevice() == nullptr)
            return juce::Result::fail(
                "Open Settings > Audio / MIDI and enable an audio output before playing drum pads.");
        return audioEngine.enqueueMidiInput(trackId, message);
    };
    drumPads.onStatus = [this](const auto& message, bool error)
    {
        setStatus(message, error);
    };
    drumPads.onAuditionChanged = [this](bool enabled)
    {
        audioEngine.setMidiAuditionEnabled(enabled);
    };
    drumPads.onPlay = [this] { togglePlayback(); };
    drumPads.onRecord = [this] { toggleRecording(); };
    drumPads.onClick = [this]
    {
        changeTransportState([](auto& state)
        {
            state.metronomeEnabled = !state.metronomeEnabled;
        });
    };
    midiEditor.setVisible(false);
    addAndMakeVisible(midiEditor);

    masteringWorkspace.setProject(&project);
    masteringWorkspace.onAlbumEdited = [this](
                                             const auto& before,
                                             const auto& after)
    {
        return perform(std::make_unique<SetMasteringAlbumCommand>(
            before,
            after));
    };
    masteringWorkspace.onReportsAdded = [this](auto reports)
    {
        perform(std::make_unique<AddRenderReportsCommand>(
            std::move(reports)));
    };
    masteringWorkspace.onProjectRepaired = [this](auto repaired)
    {
        controlSurface.discardPendingCommands();
        project = std::move(repaired);
        commandStack.clear();
        projectChanged();
    };
    masteringWorkspace.onStatus = [this](
                                      const auto& message,
                                      bool error)
    {
        setStatus(message, error);
    };
    masteringWorkspace.setVisible(false);
    addAndMakeVisible(masteringWorkspace);

    pluginBrowser = std::make_unique<PluginBrowserComponent>(pluginCatalog);
    pluginBrowser->addKeyListener(this);
    pluginBrowser->onPluginActivated = [this](const auto& entry)
    {
        addPluginToSelectedTrack(entry);
    };
    pluginBrowser->onPluginValidate = [this](const auto& entry)
    {
        validatePlugin(entry);
    };

    routingPanel = std::make_unique<RoutingPanel>();
    routingPanel->setProject(&project);
    routingPanel->onAddConnection = [this](auto connection)
    {
        perform(std::make_unique<AddRoutingConnectionCommand>(
            std::move(connection)));
    };
    routingPanel->onUpdateConnection = [this](auto before, auto after)
    {
        const auto changedGain =
            before.signalType == SignalType::audio
            && std::abs(before.gainDecibels - after.gainDecibels)
                > 0.0001f;
        const auto changedPan =
            before.signalType == SignalType::audio
            && std::abs(before.pan - after.pan) > 0.0001f;
        const auto changedMute =
            before.signalType == SignalType::audio
            && before.muted != after.muted;
        const auto* sourceTrack = project.findTrack(
            after.sourceTrackId);
        const auto preview =
            sourceTrack != nullptr
            && sourceTrack->automationArmed
            && sourceTrack->automationMode
                == AutomationMode::preview
            && (changedGain || changedPan || changedMute);
        const auto position = audioEngine.positionSeconds();
        const auto recordChanges = [
            this,
            &before,
            &after,
            changedGain,
            changedPan,
            changedMute,
            position]
        {
            const auto recordRoute = [
                this,
                &after,
                position](
                AutomationTargetType type,
                const juce::String& suffix,
                double beforeValue,
                double afterValue)
            {
                AutomationTarget target;
                target.type = type;
                target.trackId = after.sourceTrackId;
                target.routeId = after.id;
                recordAutomationGesture(
                    target,
                    after.name + suffix,
                    position,
                    position,
                    beforeValue,
                    afterValue);
            };
            if (changedGain)
                recordRoute(
                    AutomationTargetType::sendGain,
                    " level",
                    normalizedDecibels(before.gainDecibels),
                    normalizedDecibels(after.gainDecibels));
            if (changedPan)
                recordRoute(
                    AutomationTargetType::sendPan,
                    " pan",
                    (before.pan + 1.0) * 0.5,
                    (after.pan + 1.0) * 0.5);
            if (changedMute)
                recordRoute(
                    AutomationTargetType::sendMute,
                    " mute",
                    before.muted ? 1.0 : 0.0,
                    after.muted ? 1.0 : 0.0);
        };
        if (preview)
        {
            recordChanges();
            return;
        }
        if (!perform(std::make_unique<UpdateRoutingConnectionCommand>(
                before,
                after)))
            return;
        recordChanges();
    };
    routingPanel->onRemoveConnection = [this](const auto& connectionId)
    {
        perform(std::make_unique<RemoveRoutingConnectionCommand>(
            connectionId));
    };
    routingPanel->onTrackRoutingChanged = [this](
                                              const auto& trackId,
                                              auto before,
                                              auto after)
    {
        const auto changedPolarity =
            before.polarityInverted != after.polarityInverted;
        const auto changedDim =
            before.controlRoomDimmed != after.controlRoomDimmed;
        const auto* track = project.findTrack(trackId);
        const auto position = audioEngine.positionSeconds();
        const auto recordChanges = [
            this,
            &before,
            &after,
            &trackId,
            changedPolarity,
            changedDim,
            position]
        {
            if (changedPolarity)
            {
                AutomationTarget target;
                target.type = AutomationTargetType::trackPolarity;
                target.trackId = trackId;
                recordAutomationGesture(
                    target,
                    "Track polarity",
                    position,
                    position,
                    before.polarityInverted ? 1.0 : 0.0,
                    after.polarityInverted ? 1.0 : 0.0);
            }
            if (changedDim)
            {
                AutomationTarget target;
                target.type = AutomationTargetType::controlRoomDim;
                target.trackId = trackId;
                recordAutomationGesture(
                    target,
                    "Control room dim",
                    position,
                    position,
                    before.controlRoomDimmed ? 1.0 : 0.0,
                    after.controlRoomDimmed ? 1.0 : 0.0);
            }
        };
        if (track != nullptr
            && track->automationArmed
            && track->automationMode == AutomationMode::preview
            && (changedPolarity || changedDim))
        {
            recordChanges();
            return;
        }
        if (!perform(std::make_unique<SetTrackRoutingStateCommand>(
                trackId,
                before,
                after)))
            return;
        recordChanges();
    };
    routingPanel->addKeyListener(this);
    addAndMakeVisible(*routingPanel);

    insertPanel = std::make_unique<PluginInsertPanel>();
    insertPanel->setProject(&project);
    insertPanel->onAddPlugin = [this](const auto& trackId, const auto& containerId)
    {
        showPluginPickerForTrack(trackId, insertPanel->getScreenBounds(), containerId);
    };
    insertPanel->onSetChain = [this](const auto& trackId, auto inserts, const auto& description)
    {
        if (hasActiveRecordingTargets() || audioEngine.isRecording() || recordingFinalizationInProgress)
        {
            setStatus("Stop and finalize recording before editing plugin racks.", true);
            return;
        }
        perform(std::make_unique<SetPluginChainCommand>(trackId, std::move(inserts), description));
    };
    insertPanel->onBypass = [this](const auto& trackId, const auto& insertId, bool bypassed)
    {
        perform(std::make_unique<SetPluginBypassCommand>(trackId, insertId, bypassed));
    };
    insertPanel->onRemove = [this](const auto& trackId, const auto& insertId)
    {
        perform(std::make_unique<RemovePluginInsertCommand>(trackId, insertId));
    };
    insertPanel->onModeChange = [this](
                                    const auto& trackId,
                                    const auto& insertId,
                                    auto mode)
    {
        changePluginMode(trackId, insertId, mode);
    };
    insertPanel->onReplace = [this](
                                  const auto& trackId,
                                  const auto& insertId)
    {
        selectTrack(trackId);
        replacementInsertId = insertId;
        setStatus("Choose a catalog plugin to replace the missing insert.");
    };
    insertPanel->onEdit = [this](const auto& trackId, const auto& insertId)
    {
        showPluginParameters(trackId, insertId);
    };
    insertPanel->onOpenEditor = [this](
                                    const auto& trackId,
                                    const auto& insertId)
    {
        openPluginEditor(trackId, insertId);
    };
    insertPanel->onReload = [this](const auto& trackId, const auto& insertId)
    {
        if (const auto* track = project.findTrack(trackId))
        {
            const auto insert = std::find_if(
                track->inserts.cbegin(),
                track->inserts.cend(),
                [&insertId](const auto& candidate)
                {
                    return candidate.id == insertId;
                });
            if (insert != track->inserts.cend() && safeStartPlugins && !insert->bundledDevice)
            {
                setStatus("Third-party runtimes are bypassed for this launch. Restart normally to enable them.", true);
                return;
            }
            if (insert != track->inserts.cend()
                && insert->recoveryDisabled)
            {
                perform(std::make_unique<SetPluginBridgeModeCommand>(
                    trackId,
                    insertId,
                    insert->bridgeMode));
            }
        }
        audioEngine.forcePluginRuntimeReload(
            project,
            pluginRuntimeRequests(),
            insertId);
        setStatus("Reloading selected plugin runtime...");
    };
    insertPanel->addKeyListener(this);
    addAndMakeVisible(*insertPanel);

    inspectorViewport.setViewedComponent(&inspectorContent, false);
    inspectorViewport.setScrollBarsShown(true, false);
    inspectorViewport.setScrollBarThickness(8);
    inspectorViewport.setWantsKeyboardFocus(false);
    addAndMakeVisible(inspectorViewport);
    for (auto* component : std::array<juce::Component*, 19> {
             &inspectorName,
             &inspectorDetails,
             &inputLabel,
             &inputSelector,
             &stereoInputButton,
             &monitorButton,
             &outputLabel,
             &outputSelector,
             &volumeLabel,
             &panLabel,
             &volumeSlider,
             &panSlider,
             &muteButton,
             &soloButton,
             &armButton,
             &trackColourButton,
             &clipEffectsButton,
             routingPanel.get(),
             insertPanel.get()
         })
    {
        inspectorContent.addAndMakeVisible(*component);
    }

    inspectorRibbonTabs.setTabBarDepth(32);
    inspectorRibbonTabs.setOutline(1);
    inspectorRibbonTabs.addTab(
        "INSPECTOR",
        juce::Colour(StudioColours::panel),
        &inspectorViewport,
        false);
    inspectorRibbonTabs.addTab(
        "PLUGIN MANAGER",
        juce::Colour(StudioColours::panel),
        pluginBrowser.get(),
        false);
    inspectorRibbonTabs.setCurrentTabIndex(0);
    addAndMakeVisible(inspectorRibbonTabs);

    addAndMakeVisible(statusPanel);

    selectedTrackId = project.tracks.front().id;
    selectTrack(selectedTrackId);
    refreshInputControls();

    setStatus("Preparing required startup services.");
    controlSurface.onEvents = [this](auto events) { handleControlSurfaceEvents(events); };
    controlSurface.readState = [this]
    {
        return controlSurfaceStateForProject(project, selectedTrackId, audioEngine.isPlaying(), hasActiveRecordingTargets());
    };
    controlSurface.onStatusChanged = [this](const auto& message, bool error)
    {
        const auto previousWasSurface = statusPanel.latestMessage() == lastControlSurfaceStatus;
        lastControlSurfaceStatus = message;
        if (error || !statusIsError || previousWasSurface)
            setStatus(message, error);
        else
            logInfo("control-surface", message);
    };
    const auto& surfaceSettings = preferences.controlSurfaceSettings();
    audioEngine.setControlSurfaceInputReservation(
        surfaceSettings.enabled() ? surfaceSettings.inputDeviceId : juce::String());
    if (const auto configured = controlSurface.configure(surfaceSettings); configured.failed())
        setStatus(configured.getErrorMessage(), true);
    projectChanged(false);
    refreshWorkspaceCommands();
    commandManager.getKeyMappings()->addChangeListener(this);
    startTimerHz(30);
    setSize(1480, 900);
    showStartupHub();
}

juce::Result MainComponent::initialiseStartupAudio(const juce::XmlElement* savedSetup)
{
#if JUCE_WINDOWS
    const ScopedWindowsCrashContext crashContext(
        WindowsCrashContext::audioStartup);
#endif
    if (appShutdownPrepared)
        return juce::Result::fail("The application is shutting down.");
    if (audioInitialiseInFlight)
    {
        logError(
            "audio.startup",
            "Ignored a re-entrant audio initialization request.");
        return juce::Result::fail("Audio initialization is already in progress.");
    }
    const juce::ScopedValueSetter<bool> initialiseGuard(
        audioInitialiseInFlight,
        true);
    startupProbePassed = true;
    if (!ensureAudioDeviceManager())
        return juce::Result::fail(audioStartupError);

    if (currentAudioDevice() != nullptr)
    {
        return connectAudioEngine() ? juce::Result::ok()
                                    : juce::Result::fail(audioStartupError);
    }
    if (const auto result = deviceManager->initialiseStudioAudio(savedSetup, false);
        result.failed())
    {
        audioStartupError = result.getErrorMessage();
        setStatus(result.getErrorMessage(), true);
        return result;
    }

    return connectAudioEngine() ? juce::Result::ok() : juce::Result::fail(audioStartupError);
}

StartupDeviceSummary MainComponent::startupDeviceSummary() const
{
    StartupDeviceSummary summary;
    if (auto* device = currentAudioDevice())
    {
        summary.audioEnabled = audioEngineInitialised;
        summary.sampleRate = device->getCurrentSampleRate();
        summary.bufferSize = device->getCurrentBufferSizeSamples();
        summary.audioInputs = device->getActiveInputChannels().countNumberOfSetBits();
        summary.audioOutputs = device->getActiveOutputChannels().countNumberOfSetBits();
    }
    if (deviceManager != nullptr && controlSurface.hardwareAvailable())
    {
        summary.midiAvailable = true;
        summary.retrospectiveCapture = summary.audioEnabled;
        for (const auto& input : juce::MidiInput::getAvailableDevices())
            if (deviceManager->isMidiInputDeviceEnabled(input.identifier))
                ++summary.enabledMidiInputs;
        summary.enabledMidiOutputs = deviceManager->getDefaultMidiOutput() != nullptr ? 1 : 0;
        summary.unavailableMidiDevices = startupUnavailableMidiDevices;
    }
    return summary;
}

juce::String MainComponent::startupAudioDescription() const { return statusPanel.latestMessage(); }

bool MainComponent::startupAudioHasWarning() const noexcept { return startupAudioWarning; }

void MainComponent::disableStartupAudio()
{
    controlSurface.setHardwareAvailable(false);
    audioEngine.shutdown();
    audioEngineInitialised = false;
    deviceManager.reset();
    setStatus("Audio and hardware MIDI are explicitly disabled for this launch.");
}

StartupOutcome MainComponent::initialiseStartupMidi(const juce::XmlElement* savedSetup)
{
    if (deviceManager == nullptr)
        return { StartupState::warning, StartupIssue::midiUnavailable,
                 "MIDI is disabled because no device manager is available." };
    const auto inputs = juce::MidiInput::getAvailableDevices();
    const auto outputs = juce::MidiOutput::getAvailableDevices();
    juce::StringArray enabledNames;
    auto unavailable = 0;
    for (const auto& input : inputs)
        if (deviceManager->isMidiInputDeviceEnabled(input.identifier))
            enabledNames.add(input.name);
    if (savedSetup != nullptr)
    {
        for (const auto* input : savedSetup->getChildWithTagNameIterator("MIDIINPUT"))
        {
            const auto id = input->getStringAttribute("identifier");
            const auto name = input->getStringAttribute("name");
            const auto available = std::find_if(inputs.begin(), inputs.end(), [&](const auto& device)
                { return id.isNotEmpty() ? device.identifier == id : device.name == name; });
            if (available == inputs.end() || !deviceManager->isMidiInputDeviceEnabled(available->identifier))
                ++unavailable;
        }
        const auto outputId = savedSetup->getStringAttribute("defaultMidiOutputDevice");
        const auto outputName = savedSetup->getStringAttribute("defaultMidiOutput");
        if ((outputId.isNotEmpty() || outputName.isNotEmpty())
            && deviceManager->getDefaultMidiOutput() == nullptr)
            ++unavailable;
    }
    auto detail = juce::String(enabledNames.size()) + " enabled MIDI input(s): "
        + (enabledNames.isEmpty() ? juce::String("none") : enabledNames.joinIntoString(", "))
        + ". Output: " + (deviceManager->getDefaultMidiOutput() != nullptr
            ? deviceManager->getDefaultMidiOutput()->getName() : juce::String("none"))
        + ". " + juce::String(unavailable) + " saved device(s) unavailable. "
        + (audioEngineInitialised ? "Retrospective capture is available while audio processing is active."
                                  : "Retrospective capture requires active audio processing.");
    startupUnavailableMidiDevices = unavailable;
    controlSurface.setHardwareAvailable(true);
    return { unavailable > 0 ? StartupState::warning : StartupState::succeeded,
             unavailable > 0 ? StartupIssue::midiUnavailable : StartupIssue::none, detail };
}

PluginCatalog& MainComponent::startupCatalog() noexcept { return pluginCatalog; }

StartupOutcome MainComponent::openStartupProject(const juce::File& source)
{
    if (!source.exists())
    {
        setStatus("The requested startup project is missing or inaccessible.", true);
        return { StartupState::warning, StartupIssue::projectUnavailable,
                 "The requested project is missing or inaccessible; the workspace remains available." };
    }
    if (ProjectImportService::sourceFormat(source) == ProjectSourceFormat::studioDuo)
    {
        if (!openProjectFrom(source))
            return { StartupState::warning, StartupIssue::projectUnavailable,
                     "The requested project could not be opened; the workspace remains available." };
        auto missingPlugins = 0;
        for (const auto& track : project.tracks)
            for (const auto& insert : track.inserts)
                if (!insert.isContainer() && !insert.bundledDevice
                    && !pluginCatalog.descriptionForIdentifier(insert.pluginIdentifier).has_value())
                    ++missingPlugins;
        if (missingPlugins > 0 || statusIsError)
            return { StartupState::warning, StartupIssue::projectUnavailable,
                     "The project opened with recovery/compatibility warnings and "
                        + juce::String(missingPlugins) + " missing plug-in(s). Review the project inspector." };
        return { StartupState::succeeded, StartupIssue::none,
                 "The requested project opened after its required services became available." };
    }
    openProjectSource(source);
    return { StartupState::succeeded, StartupIssue::none,
             "The requested interchange project was handed to the existing destination picker after service readiness." };
}

void MainComponent::setStartupAvailable(bool degraded)
{
    if (!startupServicesAvailable && checkUpdatesAfterStartup)
        updateService.checkForUpdates();
    startupServicesAvailable = true;
    const auto message = degraded ? "Workspace available in degraded mode. Open Help > Startup diagnostics for details."
                                 : "Ready. Required audio, MIDI and workspace services are available.";
    setStatus(message, degraded);
    if (startupHub.isVisible())
        startupHub.setStatus(message, degraded);
}

void MainComponent::openStartupIo(bool discoveryProbePassed)
{
    if (discoveryProbePassed)
        startupProbePassed = true;
    showSettings();
}

void MainComponent::bypassStartupPlugins()
{
    safeStartPlugins = true;
    projectChanged(false, false);
}

bool MainComponent::hasAudioDeviceManager() const noexcept
{
    return deviceManager != nullptr;
}

juce::AudioIODevice* MainComponent::currentAudioDevice() const noexcept
{
    return deviceManager != nullptr ? deviceManager->getCurrentAudioDevice() : nullptr;
}

bool MainComponent::ensureAudioDeviceManager()
{
    if (deviceManager != nullptr)
        return true;
#if JUCE_WINDOWS
    if (!startupProbePassed)
    {
        juce::XmlElement discovery("DEVICESETUP");
        discovery.setAttribute("deviceType", midiDeviceDiscoveryProbeType);
        if (const auto result = probeAudioDeviceSetup(discovery); result.failed())
        {
            audioStartupError =
                "Audio/MIDI discovery failed: " + result.getErrorMessage()
                + " Audio remains disabled. Check the logs and any crash report before retrying Settings.";
            setStatus(audioStartupError, true);
            return false;
        }
    }
#endif
    logInfo("audio.startup", "Creating the audio and MIDI device manager.");
    flushStudioLog();
    deviceManager = std::make_unique<StudioAudioDeviceManager>();
    audioStartupError.clear();
    return true;
}

bool MainComponent::connectAudioEngine()
{
    if (audioEngineInitialised)
        return true;
    if (deviceManager == nullptr)
    {
        audioStartupError = "Audio is disabled. Open I/O to choose a device.";
        setStatus("Audio is disabled. Open Settings to choose a device.", true);
        return false;
    }

    logInfo("audio.startup", "Attaching the audio engine to the open device.");
    flushStudioLog();
    if (const auto result = audioEngine.initialise(*deviceManager);
        result.failed())
    {
        audioStartupError = result.getErrorMessage();
        setStatus(result.getErrorMessage(), true);
        return false;
    }
    audioEngineInitialised = true;

    if (const auto result = audioEngine.updateProject(
            project,
            pluginRuntimeRequests());
        result.failed())
    {
        audioStartupError = result.getErrorMessage();
        audioEngine.shutdown();
        audioEngineInitialised = false;
        setStatus(result.getErrorMessage(), true);
        return false;
    }

    if (!preserveStartupAudioSetup)
        if (const auto saveResult = deviceManager->saveCurrentSetup(); saveResult.failed())
            logError("audio.settings", saveResult.getErrorMessage());

    refreshInputControls();
    if (auto* device = currentAudioDevice())
    {
        const auto startupNotice = deviceManager->takeStartupNotice();
        startupAudioWarning = startupNotice.isNotEmpty();
        auto readyMessage =
            juce::String("Audio active. ")
            + deviceManager->getCurrentAudioDeviceType()
            + ": "
            + device->getName()
            + " ("
            + juce::String(
                device->getActiveInputChannels()
                    .countNumberOfSetBits())
            + " inputs, "
            + juce::String(
                device->getActiveOutputChannels()
                    .countNumberOfSetBits())
            + " outputs, "
            + juce::String(device->getCurrentSampleRate(), 0) + " Hz, "
            + juce::String(device->getCurrentBufferSizeSamples()) + " samples).";
        if (startupNotice.isNotEmpty())
            readyMessage = startupNotice + " " + readyMessage;
        setStatus(readyMessage);
    }
    return true;
}

MainComponent::~MainComponent()
{
    commandManager.getKeyMappings()->removeChangeListener(this);
    updateService.removeListener(this);
    exportWorker.removeAllJobs(true, 30000);
    exportInProgress = false;
    prepareForShutdown();
    const auto recoveryPending = std::any_of(
        project.tracks.cbegin(),
        project.tracks.cend(),
        [](const auto& track)
        {
            return std::any_of(
                track.inserts.cbegin(),
                track.inserts.cend(),
                [](const auto& insert)
                {
                    return !insert.bundledDevice
                        && insert.recoveryDisabled;
                });
        });
    if (projectPackage.exists() && !recoveryPending)
        ProjectFile::clearReducedIsolationMarker(projectPackage);
}

bool MainComponent::prepareForShutdown()
{
    if (exportInProgress)
    {
        shutdownRequestedDuringExport = true;
        setStatus("Finishing the current export before quitting.");
        return false;
    }
    if (appShutdownPrepared)
        return true;
    appShutdownPrepared = true;
    stopTimer();
    controlSurface.shutdown();
    midiEditor.drumPerformance().setKeyboardEnabled(false);
    audioEngine.setMidiAuditionEnabled(false);
    compatibilityValidator.removeAllJobs(true, 2000);
    exportWorker.removeAllJobs(true, 30000);
    if (audioEngine.isRecording())
        audioEngine.stopRecording();
    audioEngine.shutdown();
    timelineViewport.setViewedComponent(nullptr, false);
    inspectorViewport.setViewedComponent(nullptr, false);
    setLookAndFeel(nullptr);
    return true;
}

void MainComponent::paint(juce::Graphics& graphics)
{
    graphics.fillAll(juce::Colour(StudioColours::window));

    auto bounds = getLocalBounds();
    const auto header = bounds.removeFromTop(mainHeaderHeight);
    graphics.setColour(juce::Colour(StudioColours::panel));
    graphics.fillRect(header);
    graphics.setColour(juce::Colour(StudioColours::border));
    graphics.drawHorizontalLine(header.getBottom() - 1, 0.0f, static_cast<float>(getWidth()));
    if (brandLogo != nullptr)
    {
        brandLogo->drawWithin(graphics,
                              juce::Rectangle<float>(12.0f, 10.0f, 42.0f, 42.0f),
                              juce::RectanglePlacement::centred,
                              1.0f);
    }
    graphics.setColour(juce::Colour(StudioColours::text));
    graphics.setFont(juce::Font(juce::FontOptions(12.0f, juce::Font::bold)));
    graphics.drawText("STUDIO", 60, 15, 54, 18, juce::Justification::centredLeft);
    graphics.setColour(juce::Colour(StudioColours::orange));
    graphics.drawText("DUO", 60, 31, 54, 18, juce::Justification::centredLeft);
    if (startupHub.isVisible())
        return;

    const auto footer =
        bounds.removeFromBottom(transportFooterHeight);
    graphics.setColour(
        juce::Colour(StudioColours::transport));
    graphics.fillRect(footer);
    graphics.setColour(juce::Colour(StudioColours::border));
    graphics.drawHorizontalLine(
        footer.getY(),
        0.0f,
        static_cast<float>(getWidth()));
    const auto positionBounds =
        positionLabel.getBounds().toFloat().reduced(1.0f);
    if (!positionBounds.isEmpty())
    {
        graphics.setColour(
            juce::Colour(StudioColours::transportRaised)
                .darker(0.18f));
        graphics.fillRoundedRectangle(
            positionBounds,
            3.0f);
        graphics.setColour(
            juce::Colour(StudioColours::border));
        graphics.drawRoundedRectangle(
            positionBounds,
            3.0f,
            1.0f);
        graphics.drawVerticalLine(
            positionLabel.getX() - 6,
            static_cast<float>(footer.getY() + 7),
            static_cast<float>(footer.getBottom() - 7));
    }
    if (metronomeButton.getWidth() > 0)
    {
        graphics.setColour(
            juce::Colour(StudioColours::border));
        graphics.drawVerticalLine(
            metronomeButton.getX() - 6,
            static_cast<float>(footer.getY() + 7),
            static_cast<float>(footer.getBottom() - 7));
    }
    if (inspectorPanelToggleButton.getWidth() > 0)
    {
        graphics.setColour(
            juce::Colour(StudioColours::border));
        graphics.drawVerticalLine(
            inspectorPanelToggleButton.getX() - 6,
            static_cast<float>(footer.getY() + 7),
            static_cast<float>(footer.getBottom() - 7));
    }
    const auto bodyTop = mainHeaderHeight;
    constexpr auto resizerThickness = 6;
    const auto showMidiEditor =
        project.findMidiClip(selectedClipId) != nullptr;
    const auto lowerPanelHeight = showMidiEditor
        ? midiEditorHeight
        : mixerPanelHeight;
    const auto lowerPanelTop =
        getHeight()
        - transportFooterHeight
        - lowerPanelHeight;
    const auto bodyBottom = lowerPanelTop - resizerThickness;
    const auto inspectorLeft =
        getWidth() - inspectorPanelWidth;
    graphics.setColour(juce::Colour(StudioColours::panel));
    graphics.fillRect(0,
                      bodyTop,
                      leftPanelWidth,
                      bodyBottom - bodyTop);
    if (inspectorPanelWidth > 0)
    {
        graphics.fillRect(
            inspectorLeft,
            bodyTop,
            inspectorPanelWidth,
            bodyBottom - bodyTop);
    }
    graphics.setColour(juce::Colour(StudioColours::panel));
    graphics.fillRect(leftPanelWidth + resizerThickness,
                      bodyTop,
                      getWidth()
                          - leftPanelWidth
                          - inspectorPanelWidth
                          - resizerThickness * 2,
                      38);
    graphics.setColour(juce::Colour(StudioColours::border));
    graphics.drawHorizontalLine(bodyTop + 37,
                                static_cast<float>(
                                    leftPanelWidth + resizerThickness),
                                static_cast<float>(
                                    inspectorLeft
                                        - resizerThickness));

    graphics.setColour(juce::Colour(StudioColours::secondaryText));
    graphics.setFont(10.5f);
    if (!leftPanelCollapsed)
    {
        graphics.drawText(
            "SESSION",
            16,
            bodyTop + 12,
            100,
            18,
            juce::Justification::centredLeft);
    }
    if (lowerPanelHeight > 0)
    {
        graphics.drawText(
                          showMidiEditor
                              ? (project.findMidiClip(selectedClipId)
                                         ->editorMode
                                     == MidiEditorMode::drums
                                     ? "METAL DRUM EDITOR"
                                     : "PIANO ROLL")
                              : "MIXER",
                          14,
                          lowerPanelTop + 8,
                          180,
                          18,
                          juce::Justification::centredLeft);
    }
}

void MainComponent::resized()
{
    auto bounds = getLocalBounds();
    auto header = bounds.removeFromTop(mainHeaderHeight);
    const auto startupMode =
        startupHub.isVisible();
    for (auto* component :
         std::array<juce::Component*, 6> {
             &newButton,
             &openButton,
             &saveButton,
             &exportButton,
             &projectLabel,
             &statusPanel
         })
    {
        component->setVisible(!startupMode);
    }
    for (auto* component :
         std::array<juce::Component*, 13> {
             &positionLabel,
             &stopButton,
             &playButton,
             &recordButton,
             &loopButton,
             &loopRangeButton,
             &metronomeButton,
             &meterLabel,
             &tempoLabel,
             &tempoSlider,
             &inspectorPanelToggleButton,
             &mixerPanelToggleButton,
             &sessionPanelToggleButton
         })
    {
        component->setVisible(!startupMode);
    }
    settingsButton.setVisible(true);
    helpButton.setVisible(true);
    logoButton.setBounds(
        0,
        0,
        126,
        mainHeaderHeight);
    logoButton.toFront(false);
    if (startupMode)
    {
        auto topRow = header.reduced(14, 8);
        topRow.removeFromLeft(126);
        settingsButton.setBounds(
            topRow.removeFromLeft(38)
                .reduced(3, 8));
        helpButton.setBounds(
            topRow.removeFromLeft(38)
                .reduced(3, 8));
        startupHub.setBounds(
            getLocalBounds()
                .withTrimmedTop(
                    mainHeaderHeight));
        startupHub.toFront(false);
        exportInputBlocker.setBounds(
            getLocalBounds());
        if (exportInputBlocker.isVisible())
            exportInputBlocker.toFront(false);
        return;
    }
    auto status =
        bounds.removeFromBottom(transportFooterHeight);
    constexpr auto resizerThickness = 6;
    const auto showMidiEditor =
        project.findMidiClip(selectedClipId) != nullptr;
    const auto lowerPanelHeight = showMidiEditor
        ? midiEditorHeight
        : mixerPanelHeight;
    auto lowerPanelBounds = bounds.removeFromBottom(lowerPanelHeight);
    auto mixerResizerBounds = bounds.removeFromBottom(
        resizerThickness);
    auto left = bounds.removeFromLeft(leftPanelWidth);
    auto leftResizerBounds = bounds.removeFromLeft(
        resizerThickness);
    auto right =
        bounds.removeFromRight(inspectorPanelWidth);
    auto inspectorResizerBounds =
        bounds.removeFromRight(resizerThickness);

    mixer->setBounds(lowerPanelBounds);
    mixer->setVisible(!showMidiEditor && mixerPanelHeight > 0);
    midiEditor.setBounds(lowerPanelBounds);
    midiEditor.setVisible(showMidiEditor);
    mixerPanelResizer->setBounds(mixerResizerBounds);
    leftPanelResizer->setBounds(leftResizerBounds);
    inspectorPanelResizer->setBounds(
        inspectorResizerBounds);
    inspectorRibbonTabs.setBounds(right);
    inspectorRibbonTabs.setVisible(
        inspectorPanelWidth > 0);
    inspectorContent.setSize(
        juce::jmax(1, inspectorViewport.getWidth() - 8),
        juce::jmax(900, inspectorViewport.getHeight()));
    const auto wrapEditingToolbar = bounds.getWidth() < 720;
    auto toolbarBounds = bounds.removeFromTop(wrapEditingToolbar ? 72 : 38).reduced(7, 4);
    auto editToolbar = toolbarBounds.removeFromTop(30);
    auto zoomControls = editToolbar.removeFromRight(124);
    zoomOutButton.setBounds(zoomControls.removeFromLeft(32).reduced(2));
    zoomResetButton.setBounds(zoomControls.removeFromLeft(60).reduced(2));
    zoomInButton.setBounds(zoomControls.removeFromLeft(32).reduced(2));
    undoButton.setBounds(
        editToolbar.removeFromLeft(38).reduced(2));
    redoButton.setBounds(
        editToolbar.removeFromLeft(38).reduced(2));
    editToolbar.removeFromLeft(8);
    trimClipStartButton.setBounds(editToolbar.removeFromLeft(38).reduced(2));
    splitClipButton.setBounds(editToolbar.removeFromLeft(38).reduced(2));
    trimClipEndButton.setBounds(editToolbar.removeFromLeft(38).reduced(2));
    deleteClipButton.setBounds(editToolbar.removeFromLeft(38).reduced(2));
    if (!wrapEditingToolbar)
    {
        stretchToolButton.setBounds(editToolbar.removeFromLeft(38).reduced(2));
        automationViewButton.setBounds(editToolbar.removeFromLeft(38).reduced(2));
    }
    editToolbar.removeFromLeft(8);
    snapButton.setBounds(
        editToolbar.removeFromLeft(38).reduced(2));
    editGridSelector.setBounds(
        editToolbar.removeFromLeft(82).reduced(2));
    auto workflowToolbar = wrapEditingToolbar ? toolbarBounds : editToolbar;
    if (wrapEditingToolbar)
    {
        stretchToolButton.setBounds(workflowToolbar.removeFromLeft(38).reduced(2));
        automationViewButton.setBounds(workflowToolbar.removeFromLeft(38).reduced(2));
    }
    macroSelector.setBounds(workflowToolbar.removeFromLeft(116).reduced(2));
    runMacroButton.setBounds(workflowToolbar.removeFromLeft(32).reduced(2));
    timelineViewport.setBounds(bounds);

    auto topRow = header.reduced(14, 8);
    topRow.removeFromLeft(126);

    const auto layoutFileControls =
        [this](juce::Rectangle<int> area, int verticalInset)
        {
            newButton.setBounds(
                area.removeFromLeft(38).reduced(3, verticalInset));
            openButton.setBounds(
                area.removeFromLeft(38).reduced(3, verticalInset));
            saveButton.setBounds(
                area.removeFromLeft(38).reduced(3, verticalInset));
            exportButton.setBounds(
                area.removeFromLeft(38).reduced(3, verticalInset));
            settingsButton.setBounds(
                area.removeFromLeft(38).reduced(3, verticalInset));
            helpButton.setBounds(
                area.removeFromLeft(38).reduced(3, verticalInset));
        };
    const auto layoutTempoControls =
        [this](juce::Rectangle<int> area, int verticalInset)
        {
            tempoLabel.setBounds(
                area.removeFromRight(38).reduced(0, verticalInset));
            tempoSlider.setBounds(area.reduced(3, verticalInset));
        };

    layoutFileControls(topRow.removeFromLeft(228), 8);
    auto statusArea = topRow.removeFromRight(
        juce::jmin(360, topRow.getWidth() / 2));
    statusPanel.setBounds(statusArea.reduced(8, 4));
    projectLabel.setBounds(topRow.reduced(8, 4));

    auto footerControls = status.reduced(8, 4);
    auto panelControls =
        footerControls.removeFromRight(270);
    inspectorPanelToggleButton.setBounds(
        panelControls.removeFromLeft(90).reduced(2, 1));
    mixerPanelToggleButton.setBounds(
        panelControls.removeFromLeft(90).reduced(2, 1));
    sessionPanelToggleButton.setBounds(
        panelControls.removeFromLeft(90).reduced(2, 1));
    constexpr auto transportWidth = 5 * 38;
    constexpr auto tempoWidth = 200;
    const auto positionWidth = juce::jlimit(
        140,
        220,
        footerControls.getWidth()
            - transportWidth
            - tempoWidth
            - 16);
    const auto minimumTransportX =
        footerControls.getX() + positionWidth + 8;
    const auto maximumTransportX =
        footerControls.getRight()
        - tempoWidth
        - transportWidth
        - 8;
    const auto transportX = juce::jlimit(
        minimumTransportX,
        maximumTransportX,
        status.getCentreX() - transportWidth / 2);
    positionLabel.setBounds(
        transportX - positionWidth - 8,
        footerControls.getY(),
        positionWidth,
        footerControls.getHeight());
    auto transportButtons = juce::Rectangle<int>(
        transportX,
        footerControls.getY(),
        transportWidth,
        footerControls.getHeight());
    stopButton.setBounds(
        transportButtons.removeFromLeft(38).reduced(3, 1));
    playButton.setBounds(
        transportButtons.removeFromLeft(38).reduced(3, 1));
    recordButton.setBounds(
        transportButtons.removeFromLeft(38).reduced(3, 1));
    loopButton.setBounds(
        transportButtons.removeFromLeft(38).reduced(3, 1));
    loopRangeButton.setBounds(
        transportButtons.removeFromLeft(38).reduced(3, 1));
    auto tempoControls = juce::Rectangle<int>(
        transportX + transportWidth + 8,
        footerControls.getY(),
        tempoWidth,
        footerControls.getHeight());
    metronomeButton.setBounds(
        tempoControls.removeFromLeft(38).reduced(3, 1));
    meterLabel.setBounds(
        tempoControls.removeFromLeft(42).reduced(2, 1));
    layoutTempoControls(tempoControls, 2);
    mixerPanelToggleButton.setEnabled(!showMidiEditor);
    auto sessionPanel =
        left.reduced(
            leftPanelCollapsed ? 8 : 14,
            42);
    addTrackButton.setBounds(sessionPanel.removeFromTop(34));
    sessionPanel.removeFromTop(8);
    addBusButton.setBounds(sessionPanel.removeFromTop(34));
    sessionPanel.removeFromTop(8);
    importButton.setBounds(sessionPanel.removeFromTop(34));
    sessionPanel.removeFromTop(8);
    duplicateTrackButton.setBounds(sessionPanel.removeFromTop(34));
    sessionPanel.removeFromTop(8);
    deleteTrackButton.setBounds(sessionPanel.removeFromTop(34));
    sessionPanel.removeFromTop(8);
    trackingButton.setBounds(sessionPanel.removeFromTop(34));
    sessionPanel.removeFromTop(8);
    automationButton.setBounds(sessionPanel.removeFromTop(34));
    sessionPanel.removeFromTop(18);
    newMidiClipButton.setBounds(sessionPanel.removeFromTop(34));

    auto inspector = inspectorContent.getLocalBounds().reduced(16, 8);
    inspectorName.setBounds(inspector.removeFromTop(28));
    inspectorDetails.setBounds(inspector.removeFromTop(24));
    if (clipEffectsButton.isVisible())
        clipEffectsButton.setBounds(inspector.removeFromTop(30).reduced(0, 2));
    inspector.removeFromTop(12);
    inputLabel.setBounds(inspector.removeFromTop(20));
    inputSelector.setBounds(inspector.removeFromTop(30));
    inspector.removeFromTop(6);
    auto inputToggles = inspector.removeFromTop(28);
    stereoInputButton.setBounds(inputToggles.removeFromLeft(94).reduced(2));
    monitorButton.setBounds(inputToggles.removeFromLeft(100).reduced(2));
    inspector.removeFromTop(8);
    outputLabel.setBounds(inspector.removeFromTop(20));
    outputSelector.setBounds(inspector.removeFromTop(30));
    inspector.removeFromTop(8);
    auto mixLabels = inspector.removeFromTop(20);
    volumeLabel.setBounds(mixLabels.removeFromLeft(109));
    panLabel.setBounds(mixLabels);
    auto mixControls = inspector.removeFromTop(96);
    volumeSlider.setBounds(mixControls.removeFromLeft(109).reduced(5, 0));
    panSlider.setBounds(mixControls.reduced(5, 0));
    inspector.removeFromTop(14);
    auto toggles = inspector.removeFromTop(34);
    muteButton.setBounds(toggles.removeFromLeft(40).reduced(2));
    soloButton.setBounds(toggles.removeFromLeft(40).reduced(2));
    armButton.setBounds(toggles.removeFromLeft(40).reduced(2));
    trackColourButton.setBounds(
        toggles.removeFromLeft(40).reduced(2));
    inspector.removeFromTop(10);
    routingPanel->setBounds(
        inspector.removeFromTop(
            routingPanel->preferredHeight()));
    inspector.removeFromTop(6);
    insertPanel->setBounds(inspector);

    updateTimelineSize();
    timeline.setViewportPosition(timelineViewport.getViewPositionX());
    sessionPanelToggleButton.toFront(false);
    inspectorPanelToggleButton.toFront(false);
    mixerPanelToggleButton.toFront(false);
    masteringWorkspace.setBounds(
        getLocalBounds()
            .withTrimmedTop(mainHeaderHeight)
            .withTrimmedBottom(transportFooterHeight));
    masteringWorkspace.setVisible(masteringWorkspaceVisible);
    if (masteringWorkspaceVisible)
        masteringWorkspace.toFront(false);
    startupHub.setBounds(
        getLocalBounds()
            .withTrimmedTop(mainHeaderHeight)
            .withTrimmedBottom(
                transportFooterHeight));
    if (startupHub.isVisible())
        startupHub.toFront(false);
    exportInputBlocker.setBounds(getLocalBounds());
    if (exportInputBlocker.isVisible())
        exportInputBlocker.toFront(false);
}

void MainComponent::timerCallback()
{
    if (audioInitialiseInFlight)
        return;
    pollControlSurface();
    if (auto calibration = audioEngine.takeLatencyCalibrationResult();
        calibration.has_value())
    {
        const auto routeId = calibratingReampRouteId;
        calibratingReampRouteId.clear();
        if (calibration->result.failed())
        {
            showError("Reamp calibration failed",
                      calibration->result.getErrorMessage());
        }
        else
        {
            changeReampRoutes([routeId, calibration](auto& routes)
            {
                const auto route = std::find_if(
                    routes.begin(),
                    routes.end(),
                    [&routeId](const auto& candidate)
                    {
                        return candidate.id == routeId;
                    });
                if (route != routes.end())
                    route->latencySamples = calibration->latencySamples;
            });
            setStatus("Measured reamp round-trip latency: "
                          + juce::String(calibration->latencySamples)
                          + " samples.");
        }
    }

    if (hasActiveRecordingTargets()
        && !audioEngine.isPlaying()
        && !recordingFinalizationInProgress)
    {
        finishRecording();
        return;
    }

    const auto position = audioEngine.positionSeconds();
    timeline.setPlayheadSeconds(position);
    positionLabel.setText(positionText(position, project),
                          juce::dontSendNotification);
    const auto musicalPosition =
        project.musicalPositionAt(position);
    meterLabel.setText(
        juce::String(musicalPosition.meter.numerator)
            + " / "
            + juce::String(
                musicalPosition.meter.denominator),
        juce::dontSendNotification);
    const auto playing = audioEngine.isPlaying();
    midiEditor.setTransportPosition(position, playing);
    playButton.setIcon(playing ? StudioIcon::pause : StudioIcon::play);
    playButton.setAccessibleLabel(playing ? "Pause" : "Play");
    playButton.setTooltip(
        playing ? "Pause playback (Space)" : "Play (Space)");
    const auto recording = hasActiveRecordingTargets();
    midiEditor.drumPerformance().setTransportState(
        juce::String(musicalPosition.bar) + "." + juce::String(musicalPosition.beat)
            + "  " + juce::String(project.tempoAt(position), 1) + " BPM",
        playing, recording, project.metronomeEnabled,
        recording && position < activeRecordingPlan.captureStartSeconds
            && audioEngine.midiRecordingDurationSeconds() <= 0.0);
    recordButton.setIcon(
        recording ? StudioIcon::stop : StudioIcon::record);
    recordButton.setAccessibleLabel(
        recording ? "Stop recording" : "Start recording");
    recordButton.setTooltip(
        recording
            ? "Stop recording at the current position"
            : "Record armed audio, MIDI, and instrument tracks");
    recordButton.setColour(juce::TextButton::buttonColourId,
                           juce::Colour(recording ? StudioColours::orange
                                                 : StudioColours::transportRaised));
    mixer->setPeaks(audioEngine.leftPeak(), audioEngine.rightPeak());
    mixer->setMeters(audioEngine.trackMeterSnapshots());
    auto runtimeStatuses = audioEngine.pluginRuntimeStatuses();
    const auto drumPreset = findDrumPresetTarget(
        project.findTrack(selectedTrackId), runtimeStatuses);
    midiEditor.drumPerformance().setSoundPresetContext(
        drumPreset.has_value()
            ? juce::roundToInt(drumPreset->parameter.value
                              * static_cast<float>(DrumDeviceProcessor::soundPresetNames().size() - 1))
            : -1);
    auto runtimeMetadataChanged = false;
    for (const auto& status : runtimeStatuses)
    {
        for (auto& track : project.tracks)
        {
            const auto insert = std::find_if(track.inserts.begin(),
                                             track.inserts.end(),
                                             [&status](const auto& candidate)
            {
                return candidate.id == status.insertId;
            });
            if (insert == track.inserts.end())
                continue;

            if (status.state
                    == StudioAudioEngine::PluginRuntimeStatus::State::ready
                && (insert->latencySamples != status.latencySamples
                    || std::abs(insert->tailSeconds - status.tailSeconds)
                        > 0.000001
                    || (!insert->bundledDevice && insert->outputBusNames != status.outputBusNames)))
            {
                insert->latencySamples = status.latencySamples;
                insert->tailSeconds = status.tailSeconds;
                if (!insert->bundledDevice)
                    insert->outputBusNames = status.outputBusNames;
                runtimeMetadataChanged = true;
            }
            if (status.state
                == StudioAudioEngine::PluginRuntimeStatus::State::ready)
            {
                pluginCatalog.recordRuntimeReady(*insert);
            }
            else if (status.state
                     == StudioAudioEngine::PluginRuntimeStatus::State::missing)
            {
                pluginCatalog.recordRuntimeFailure(
                    *insert,
                    PluginFailureKind::missing,
                    status.message);
            }
            else if (status.state
                     == StudioAudioEngine::PluginRuntimeStatus::State::failed)
            {
                const auto failure =
                    status.message.containsIgnoreCase("timeout")
                        || status.message.containsIgnoreCase("respond")
                    ? PluginFailureKind::timeout
                    : PluginFailureKind::runtimeCrash;
                pluginCatalog.recordRuntimeFailure(
                    *insert,
                    failure,
                    status.message);
            }
            break;
        }
    }
    if (runtimeMetadataChanged)
        projectChanged();

    insertPanel->setRuntimeStatuses(std::move(runtimeStatuses),
                                    audioEngine.pluginLateBlockCount(),
                                    audioEngine.pluginRackMidiEventDropCount());
    const auto rackMidiDrops = audioEngine.pluginRackMidiEventDropCount();
    if (rackMidiDrops != lastRackMidiDropCount)
    {
        lastRackMidiDropCount = rackMidiDrops;
        setStatus("Parallel rack MIDI capacity exceeded: " + juce::String(rackMidiDrops)
            + " events dropped.", true);
    }
    if (recording)
    {
        auto progress = audioEngine.recordingProgress();
        std::vector<TimelineComponent::RecordingPreview> previews;
        previews.reserve(
            activeRecordingTargets.size()
            + activeMidiRecordingTrackIds.size());
        for (std::size_t index = 0; index < activeRecordingTargets.size(); ++index)
        {
            TimelineComponent::RecordingPreview preview;
            preview.trackId = activeRecordingTargets[index].parentTrackId;
            preview.startSeconds = recordingStartSeconds;
            if (index < progress.size())
            {
                preview.durationSeconds = progress[index].durationSeconds;
                preview.waveformPeaks = std::move(progress[index].waveform);
            }
            previews.push_back(std::move(preview));
        }
        const auto midiDuration =
            audioEngine.midiRecordingDurationSeconds();
        for (const auto& trackId : activeMidiRecordingTrackIds)
        {
            previews.push_back({
                trackId,
                recordingStartSeconds,
                midiDuration,
                {}
            });
        }
        const auto duration = progress.empty()
            ? midiDuration
            : progress.front().durationSeconds;
        const auto trackCount = activeRecordingTargets.size()
            + activeMidiRecordingTrackIds.size();
        timeline.setRecordingPreviews(std::move(previews));
        setStatus("Recording "
                      + juce::String(static_cast<int>(trackCount))
                      + (trackCount == 1 ? " track, " : " tracks, ")
                      + juce::String(duration, 1)
                      + " s. Press STOP REC or STOP to finish.",
                  false,
                  false);
    }
    timeline.setViewportPosition(timelineViewport.getViewPositionX());
    updateTimelineSize();

    auto viewportX = timelineViewport.getViewPositionX();
    if (playing || recording)
    {
        const auto playheadX = static_cast<int>(timeline.xForSeconds(position));
        const auto headerWidth = static_cast<int>(timeline.xForSeconds(0.0));
        const auto visibleLeft = viewportX + headerWidth + 48;
        const auto visibleRight = viewportX + timelineViewport.getWidth() - 96;
        if (playheadX > visibleRight)
            viewportX = juce::jmax(0,
                                   playheadX
                                       - static_cast<int>(timelineViewport.getWidth() * 0.68));
        else if (playheadX < visibleLeft)
            viewportX = juce::jmax(0, playheadX - headerWidth - 48);
        timelineViewport.setViewPosition(viewportX,
                                         timelineViewport.getViewPositionY());
        viewportX = timelineViewport.getViewPositionX();
    }
    timeline.setViewportPosition(viewportX);

    if (playAfterRuntimeTransition
        && !audioEngine.pluginRuntimeTransitionPending()
        && !recordingFinalizationInProgress)
    {
        playAfterRuntimeTransition = false;
        audioEngine.play();
    }

    if (deviceManager != nullptr && ++inputConfigurationPollTicks >= 30)
    {
        inputConfigurationPollTicks = 0;
        auto* device = currentAudioDevice();
        const auto signature = audioDeviceConfigurationSignature(*deviceManager, controlSurface.hardwareAvailable());
        if (signature != inputConfigurationSignature)
        {
            inputConfigurationSignature = signature;
            refreshInputControls();
            if (device != nullptr && !audioEngineInitialised)
            {
                connectAudioEngine();
            }
            else if (audioEngineInitialised)
            {
                if (const auto result = audioEngine.updateProject(
                        project,
                        pluginRuntimeRequests());
                    result.failed())
                {
                    setStatus(result.getErrorMessage(), true);
                }
                if (device != nullptr && !preserveStartupAudioSetup)
                {
                    if (const auto result =
                            deviceManager->saveCurrentSetup();
                        result.failed())
                    {
                        setStatus(
                            result.getErrorMessage(),
                            true);
                    }
                }
            }
        }
    }

    const auto catalogRevision = pluginCatalog.revision();
    if (!pluginCatalog.isScanning() && catalogRevision != lastRuntimeCatalogRevision)
    {
        lastRuntimeCatalogRevision = catalogRevision;
        if (const auto result = audioEngine.updateProject(project,
                                                          pluginRuntimeRequests()); result.failed())
            setStatus(result.getErrorMessage(), true);
    }
}

bool MainComponent::keyPressed(const juce::KeyPress& key, juce::Component*)
{
    return keyPressed(key);
}

bool MainComponent::keyPressed(const juce::KeyPress& key)
{
    return handleWorkspaceKey(key);
}

void MainComponent::createNewProject()
{
    promptNewProjectName(ProjectTemplates::createBlankSong());
}

void MainComponent::createProjectFromTemplate(
    const juce::String& templateId)
{
    auto templateProject =
        ProjectTemplates::create(templateId);
    if (!templateProject)
    {
        startupHub.setStatus(
            "The selected song template is unavailable.",
            true);
        return;
    }
    promptNewProjectName(std::move(*templateProject));
}

void MainComponent::promptNewProjectName(Project newProject)
{
    if (!projectReplacementAvailable())
        return;
    const auto directory =
        juce::File::getSpecialLocation(juce::File::userDocumentsDirectory);
    const auto suggestedName = preferences.suggestProjectName(
        newProject.name, directory,
        startupHub.isVisible() ? juce::String() : project.name);
    auto* dialog = createProjectNameDialog(suggestedName, this).release();
    dialog->centreAroundComponent(this, 480, 190);
    const juce::Component::SafePointer<juce::AlertWindow> dialogSafe(dialog);
    dialog->enterModalState(
        true,
        juce::ModalCallbackFunction::create(
            [safe = juce::Component::SafePointer<MainComponent>(this),
             dialogSafe, projectId = project.id, directory,
             replacement = std::move(newProject)](int result) mutable
            {
                if (result != 1 || safe == nullptr || dialogSafe == nullptr
                    || safe->project.id != projectId)
                    return;
                const auto name = dialogSafe->getTextEditorContents("name").trim();
                if (name.isEmpty() || juce::File::createLegalFileName(name).isEmpty())
                {
                    safe->showError("Song name unavailable",
                                    "Enter a song name containing a valid filename character.");
                    return;
                }
                safe->confirmProjectReplacement(
                    [safe, projectId, directory, name,
                     projectToCreate = std::move(replacement)]() mutable
                    {
                        if (safe == nullptr || safe->project.id != projectId)
                            return;
                        projectToCreate.name = safe->preferences.suggestProjectName(
                            name, directory,
                            safe->startupHub.isVisible() ? juce::String() : safe->project.name);
                        const auto createdName = projectToCreate.name;
                        safe->replaceWithUnsavedProject(
                            std::move(projectToCreate), "Created " + createdName + ".");
                    });
            }),
        true);
}

void MainComponent::replaceWithUnsavedProject(
    Project replacement,
    const juce::String& statusMessage)
{
    if (hasActiveRecordingTargets() || recordingFinalizationInProgress)
    {
        setStatus(
            "Stop and finalize the current recording before creating a project.",
            true);
        return;
    }

    audioEngine.stop();
    if (projectPackage.exists())
        ProjectFile::clearReducedIsolationMarker(projectPackage);
    controlSurface.discardPendingCommands();
    project = std::move(replacement);
    projectPackage = juce::File();
    transientCompatibilityReport.reset();
    reducedIsolationMarkerSignature.clear();
    activeAutomationGesture.reset();
    pendingAutomationPreview.reset();
    commandStack.clear();
    selectedClipId.clear();
    copiedClipId.clear();
    selectedTrackId = project.tracks.empty()
        ? juce::String()
        : project.tracks.front().id;
    tempoSlider.setValue(project.tempo, juce::dontSendNotification);
    loopButton.setToggleState(project.loopEnabled, juce::dontSendNotification);
    dirty = false;
    selectTrack(selectedTrackId);
    projectChanged(false, false);
    startupHub.setVisible(false);
    resized();
    repaint();
    setStatus(statusMessage);
}

void MainComponent::beginOpenProject()
{
    if (!projectReplacementAvailable())
        return;
    fileChooser = std::make_unique<juce::FileChooser>(
        "Open or import a project",
        projectPackage.exists() ? projectPackage.getParentDirectory()
                                : juce::File::getSpecialLocation(juce::File::userDocumentsDirectory),
        ProjectImportService::openFilePatterns,
        true,
        true,
        this);

    const auto chooserFlags = juce::FileBrowserComponent::openMode
        | juce::FileBrowserComponent::canSelectFiles
        | juce::FileBrowserComponent::canSelectDirectories;
    fileChooser->launchAsync(chooserFlags, [safe = juce::Component::SafePointer<MainComponent>(this)](const auto& chooser)
    {
        if (safe == nullptr)
            return;

        const auto result = chooser.getResult();
        safe->fileChooser.reset();
        if (result.exists())
            safe->openProjectSource(result);
    });
}

bool MainComponent::projectReplacementAvailable()
{
    if (!startupServicesAvailable)
    {
        setStatus("Wait for required startup services or use the startup recovery actions.", true);
        return false;
    }
    if (hasActiveRecordingTargets() || audioEngine.isRecording()
        || recordingFinalizationInProgress)
    {
        showError("Project unavailable",
                  "Stop and finalize recording before opening or importing a project.");
        return false;
    }
    if (exportInProgress || fileChooser != nullptr)
    {
        setStatus("Another save, import, export, or file selection is already in progress.", true);
        return false;
    }
    return true;
}

void MainComponent::confirmProjectReplacement(std::function<void()> continuation)
{
    if (!projectReplacementAvailable())
        return;
    if (startupHub.isVisible() || (!dirty && projectPackage.exists()))
    {
        continuation();
        return;
    }
    juce::AlertWindow::showAsync(
        juce::MessageBoxOptions()
            .withIconType(juce::MessageBoxIconType::QuestionIcon)
            .withTitle("Save the current project?")
            .withMessage("Save the current project before opening or importing another, "
                         "continue without saving, or cancel.")
            .withButton("Save and Continue")
            .withButton("Continue Without Saving")
            .withButton("Cancel")
            .withAssociatedComponent(this),
        [safe = juce::Component::SafePointer<MainComponent>(this),
         projectId = project.id,
         onConfirmed = std::move(continuation)](int choice)
        {
            if (safe == nullptr || safe->project.id != projectId)
                return;
            if (choice == 1)
            {
                safe->returnToStartupHubAfterSave = false;
                safe->actionAfterSuccessfulSave = onConfirmed;
                safe->beginSaveProject();
            }
            else if (choice == 2)
                onConfirmed();
        });
}

void MainComponent::openProjectSource(const juce::File& source)
{
    if (!source.exists())
    {
        showError("Project unavailable", "The selected project does not exist: " + source.getFullPathName());
        if (startupHub.isVisible())
            startupHub.setStatus("The selected project is missing or inaccessible.", true);
        return;
    }
    if (!ProjectImportService::supportsProjectSource(source))
    {
        showError("Unsupported project",
                  "Open a .studioduo package, Studio One .song, or .dawproject export. "
                  "Studio One .project files are mastering albums, not songs.");
        return;
    }
    confirmProjectReplacement(
        [safe = juce::Component::SafePointer<MainComponent>(this), source]
        {
            if (safe == nullptr)
                return;
            if (ProjectImportService::sourceFormat(source) == ProjectSourceFormat::studioDuo)
                safe->openProjectFrom(source);
            else
                safe->chooseProjectImportDestination(source);
        });
}

bool MainComponent::isInterestedInFileDrag(const juce::StringArray& files)
{
    return files.size() == 1
        && ProjectImportService::supportsProjectSource(juce::File(files[0]));
}

void MainComponent::filesDropped(const juce::StringArray& files, int x, int y)
{
    juce::ignoreUnused(x, y);
    if (files.size() != 1)
    {
        showError("Project import", "Drop one project at a time.");
        return;
    }
    openProjectSource(juce::File(files[0]));
}

void MainComponent::beginImportStudioOne()
{
    if (!projectReplacementAvailable())
        return;
    juce::AlertWindow::showAsync(
        juce::MessageBoxOptions()
            .withIconType(juce::MessageBoxIconType::InfoIcon)
            .withTitle("Import from Studio One")
            .withMessage(
                "Open a native .song directly for supported audio, tracks and mixer routing. "
                "Keep the original Media folder beside the song.\n\n"
                "For broader transfer of MIDI, automation, tempo/meter changes and plug-in data, "
                "use Studio One 6.5 Professional or later: File > Convert To > DAWproject File...\n\n"
                "Choose the .song or .dawproject below. Unsupported native content requires "
                "confirmation; your original files are never changed.")
            .withButton("Choose Project...")
            .withButton("Cancel")
            .withAssociatedComponent(this),
        [safe = juce::Component::SafePointer<MainComponent>(this)](int choice)
        {
            if (safe != nullptr && choice == 1)
                safe->chooseProjectImportSource(
                    "Import from Studio One", ProjectImportService::importFilePatterns);
        });
}

void MainComponent::beginSaveProject(bool saveAs)
{
    if (fileChooser != nullptr)
    {
        setStatus("Complete the current file selection before saving a project.", true);
        return;
    }
    if (projectPackage.exists() && !saveAs)
    {
        saveProjectTo(projectPackage);
        return;
    }

    const auto packageName = juce::File::createLegalFileName(project.name);
    if (packageName.isEmpty())
    {
        showError("Project save unavailable",
                  "Rename the song to include a valid filename character before saving.");
        return;
    }
    const auto initial = projectPackage.exists()
        ? projectPackage.getParentDirectory().getNonexistentChildFile(packageName + " copy", ".studioduo", false)
        : juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile(packageName + ".studioduo");
    fileChooser = std::make_unique<juce::FileChooser>(saveAs ? "Save Studio Duo project as" : "Save Studio Duo project",
                                                      initial,
                                                      "*.studioduo",
                                                      true,
                                                      true,
                                                      this);
    const auto chooserFlags = juce::FileBrowserComponent::saveMode
        | juce::FileBrowserComponent::canSelectFiles
        | juce::FileBrowserComponent::warnAboutOverwriting;
    fileChooser->launchAsync(chooserFlags, [safe = juce::Component::SafePointer<MainComponent>(this)](const auto& chooser)
    {
        if (safe == nullptr)
            return;

        const auto result = chooser.getResult();
        safe->fileChooser.reset();
        if (result != juce::File())
            safe->saveProjectTo(result);
        else
        {
            safe->returnToStartupHubAfterSave =
                false;
            safe->actionAfterSuccessfulSave = {};
        }
    });
}

void MainComponent::beginImportAudio()
{
    fileChooser = std::make_unique<juce::FileChooser>(
        "Import audio",
        juce::File::getSpecialLocation(juce::File::userMusicDirectory),
        "*.wav;*.wave;*.aif;*.aiff;*.flac;*.mp3;*.ogg",
        true,
        false,
        this);
    const auto chooserFlags = juce::FileBrowserComponent::openMode
        | juce::FileBrowserComponent::canSelectFiles;
    fileChooser->launchAsync(chooserFlags, [safe = juce::Component::SafePointer<MainComponent>(this)](const auto& chooser)
    {
        if (safe == nullptr)
            return;

        const auto result = chooser.getResult();
        if (result.existsAsFile())
            safe->importAudioFile(result);
        safe->fileChooser.reset();
    });
}

void MainComponent::beginExportMix()
{
    if (exportInProgress)
    {
        setStatus("A render is already in progress.", true);
        return;
    }
    if (hasActiveRecordingTargets()
        || audioEngine.isRecording()
        || recordingFinalizationInProgress)
    {
        showError("Export unavailable", "Stop and finalize recording before exporting audio.");
        return;
    }
    AudioExportOptionsComponent::show(
        &project,
        lastMixExportSettings,
        *this,
        [safe = juce::Component::SafePointer<MainComponent>(this)](
            MixExportSettings settings)
        {
            if (safe != nullptr)
                safe->chooseMixExportDestination(std::move(settings));
        });
}

void MainComponent::chooseMixExportDestination(MixExportSettings settings)
{
    const auto extension = AudioExport::extension(settings.audio.format);
    const auto initial = juce::File::getSpecialLocation(juce::File::userMusicDirectory)
        .getChildFile(juce::File::createLegalFileName(project.name + "-mix") + "." + extension);
    chooseExportDestination(initial, extension, "Export audio mix",
        [safe = juce::Component::SafePointer<MainComponent>(this), settings](const juce::File& file)
        {
            if (safe != nullptr)
                safe->exportMixTo(file, settings);
        });
}

void MainComponent::beginExportSpectrumGif()
{
    if (exportInProgress)
    {
        setStatus("A render is already in progress.", true);
        return;
    }
    if (hasActiveRecordingTargets() || audioEngine.isRecording() || recordingFinalizationInProgress)
    {
        showError("Export unavailable", "Stop and finalize recording before exporting a spectrum.");
        return;
    }
    SpectrumExportOptionsComponent::show(project, lastSpectrumExportSettings, *this,
        [safe = juce::Component::SafePointer<MainComponent>(this), projectId = project.id](SpectrumExportSettings settings)
        {
            if (safe == nullptr)
                return;
            if (safe->project.id != projectId)
            {
                safe->showError("Export unavailable", "The project changed while choosing spectrum settings.");
                return;
            }
            safe->chooseSpectrumExportDestination(std::move(settings));
        });
}

void MainComponent::chooseSpectrumExportDestination(SpectrumExportSettings settings)
{
    const auto* track = project.findTrack(settings.trackId);
    if (settings.trackId.isNotEmpty() && (track == nullptr || !project.isTrackActive(settings.trackId)))
    {
        showError("Export unavailable", "The selected spectrum track is no longer available.");
        return;
    }
    const auto name = project.name + "-" + (track != nullptr ? track->name : juce::String("mix")) + "-spectrum";
    const auto initial = juce::File::getSpecialLocation(juce::File::userMusicDirectory)
        .getChildFile(juce::File::createLegalFileName(name) + ".gif");
    chooseExportDestination(initial, "gif", "Export spectrum GIF",
        [safe = juce::Component::SafePointer<MainComponent>(this), settings](const juce::File& file)
        {
            if (safe != nullptr)
                safe->startOfflineExport(file, settings.render, settings.gif, settings.trackId);
        });
}

void MainComponent::chooseExportDestination(
    const juce::File& initial, const juce::String& extension, const juce::String& title,
    std::function<void(juce::File)> completed)
{
    fileChooser = std::make_unique<juce::FileChooser>(title,
                                                      initial,
                                                      "*." + extension,
                                                      true,
                                                      false,
                                                      this);
    const auto chooserFlags = juce::FileBrowserComponent::saveMode
        | juce::FileBrowserComponent::canSelectFiles
        | juce::FileBrowserComponent::warnAboutOverwriting;
    fileChooser->launchAsync(chooserFlags,
        [safe = juce::Component::SafePointer<MainComponent>(this),
         exportToFile = std::move(completed),
         projectId = project.id,
         extension](const auto& chooser)
    {
        if (safe == nullptr)
            return;

        const auto result = chooser.getResult();
        safe->fileChooser.reset();
        if (result == juce::File())
            return;
        if (safe->project.id != projectId)
        {
            safe->showError("Export unavailable", "The project changed while choosing the export destination.");
            return;
        }
        const auto destination = result.withFileExtension(extension);
        if (destination != result && destination.existsAsFile())
        {
            juce::AlertWindow::showAsync(
                juce::MessageBoxOptions()
                    .withIconType(juce::MessageBoxIconType::WarningIcon)
                    .withTitle("Replace existing export?")
                    .withMessage("The selected format will write "
                                 + destination.getFullPathName()
                                 + ". Replace this file?")
                    .withButton("Replace")
                    .withButton("Cancel"),
                [safe, destination, exportToFile, projectId](int choice)
                {
                    if (choice != 1 || safe == nullptr)
                        return;
                    if (safe->project.id != projectId)
                    {
                        safe->showError("Export unavailable", "The project changed before export.");
                        return;
                    }
                    exportToFile(destination);
                });
            return;
        }
        exportToFile(destination);
    });
}

void MainComponent::showExportMenu()
{
    const auto hasReport = latestCompatibilityReport() != nullptr;
    juce::PopupMenu menu;
    menu.addItem(
        "Export audio...",
        !exportInProgress,
        false,
        [this] { beginExportMix(); });
    menu.addItem("Export spectrum GIF...", !exportInProgress, false,
                 [this] { beginExportSpectrumGif(); });
    menu.addItem(
        masteringWorkspaceVisible
            ? "Close mastering and release workspace"
            : "Open mastering and release workspace",
        !exportInProgress,
        masteringWorkspaceVisible,
        [this]
        {
            setMasteringWorkspaceVisible(
                !masteringWorkspaceVisible);
        });
    menu.addSeparator();
    menu.addItem(
        "Import from Studio One...",
        !exportInProgress,
        false,
        [this] { beginImportStudioOne(); });

    juce::PopupMenu dawProjectMenu;
    dawProjectMenu.addItem(
        "Export DAWproject 1.0...",
        !exportInProgress,
        false,
        [this] { beginExportDawProject(); });
    dawProjectMenu.addItem(
        "Import DAWproject 1.0...",
        !exportInProgress,
        false,
        [this] { beginImportDawProject(); });
    dawProjectMenu.addSeparator();
    dawProjectMenu.addItem(
        "View latest compatibility report",
        hasReport,
        false,
        [this] { showLatestCompatibilityReport(); });
    dawProjectMenu.addItem(
        "Save latest compatibility report...",
        hasReport,
        false,
        [this] { beginSaveCompatibilityReport(); });
    menu.addSubMenu(
        "DAWproject 1.0",
        dawProjectMenu);

    menu.showMenuAsync(
        juce::PopupMenu::Options().withTargetComponent(
            exportButton));
}

void MainComponent::beginImportDawProject()
{
    chooseProjectImportSource("Import DAWproject 1.0", "*.dawproject");
}

void MainComponent::chooseProjectImportSource(
    const juce::String& title,
    const juce::String& patterns)
{
    if (!projectReplacementAvailable())
        return;
    auto directory = juce::File::getSpecialLocation(juce::File::userMusicDirectory);
    const auto documents = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory);
    for (const auto* folder : { "Studio One/Songs", "Studio Pro/Songs" })
        if (const auto candidate = documents.getChildFile(folder); candidate.isDirectory())
        {
            directory = candidate;
            break;
        }
    fileChooser = std::make_unique<juce::FileChooser>(
        title,
        directory,
        patterns,
        true,
        false,
        this);
    const auto chooserFlags = juce::FileBrowserComponent::openMode
        | juce::FileBrowserComponent::canSelectFiles;
    fileChooser->launchAsync(
        chooserFlags,
        [safe = juce::Component::SafePointer<MainComponent>(this)](
            const auto& chooser)
        {
            if (safe == nullptr)
                return;
            const auto source = chooser.getResult();
            safe->fileChooser.reset();
            if (source.existsAsFile())
                safe->openProjectSource(source);
        });
}

void MainComponent::chooseProjectImportDestination(
    const juce::File& sourceArchive)
{
    if (!projectReplacementAvailable())
        return;
    const auto initial = sourceArchive.getSiblingFile(
        sourceArchive.getFileNameWithoutExtension()
        + ".studioduo");
    fileChooser = std::make_unique<juce::FileChooser>(
        ProjectImportService::sourceFormat(sourceArchive) == ProjectSourceFormat::studioOneSong
            ? "Create Studio Duo project from Studio One song"
            : "Create Studio Duo project from DAWproject",
        initial,
        "*.studioduo",
        true,
        true,
        this);
    const auto chooserFlags = juce::FileBrowserComponent::saveMode
        | juce::FileBrowserComponent::canSelectFiles;
    fileChooser->launchAsync(
        chooserFlags,
        [safe = juce::Component::SafePointer<MainComponent>(this),
         sourceArchive,
         projectId = project.id](const auto& chooser)
        {
            if (safe == nullptr)
                return;
            const auto destination = chooser.getResult();
            safe->fileChooser.reset();
            if (destination == juce::File())
                return;
            if (safe->project.id != projectId)
            {
                safe->showError("Import cancelled", "The current project changed while choosing an import destination.");
                return;
            }
            safe->importProjectTo(sourceArchive, destination);
        });
}

void MainComponent::importProjectTo(
    const juce::File& sourceArchive,
    const juce::File& destinationPackage,
    bool allowPartialImport)
{
    if (!projectReplacementAvailable())
        return;
    const auto projectId = project.id;
    const auto resumePlayback = audioEngine.isPlaying();
    if (resumePlayback)
        audioEngine.pause();
    exportInProgress = true;
    shutdownRequestedDuringExport = false;
    stopTimer();
    exportInputBlocker.setVisible(true);
    exportInputBlocker.toFront(false);
    exportInputBlocker.grabKeyboardFocus();
    const auto result = ProjectImportService::importProject(
        sourceArchive,
        destinationPackage,
        allowPartialImport);
    exportInputBlocker.setVisible(false);
    startTimerHz(30);
    exportInProgress = false;
    grabKeyboardFocus();
    transientCompatibilityReport = result.report;
    if (!result.succeeded())
    {
        if (resumePlayback)
            audioEngine.play();
        setStatus(result.result.getErrorMessage(), true);
        if (startupHub.isVisible())
            startupHub.setStatus(result.result.getErrorMessage(), true);
        if (result.requiresCompatibilityConfirmation)
        {
            juce::AlertWindow::showAsync(
                juce::MessageBoxOptions()
                    .withIconType(juce::MessageBoxIconType::WarningIcon)
                    .withTitle("Review native Studio One compatibility")
                    .withMessage(
                        "This song cannot be transferred completely through the native format. "
                        "Use DAWproject, import only the supported content listed below, or cancel.\n\n"
                        + result.report.toText())
                    .withButton("Use DAWproject...")
                    .withButton("Import Supported Content")
                    .withButton("Cancel")
                    .withAssociatedComponent(this),
                [safe = juce::Component::SafePointer<MainComponent>(this),
                 sourceArchive, destinationPackage, projectId](int choice)
                {
                    if (safe == nullptr || safe->project.id != projectId)
                        return;
                    if (choice == 1)
                        safe->beginImportDawProject();
                    else if (choice == 2)
                        safe->importProjectTo(sourceArchive, destinationPackage, true);
                });
        }
        else if (ProjectImportService::sourceFormat(sourceArchive) == ProjectSourceFormat::studioOneSong)
        {
            juce::AlertWindow::showAsync(
                juce::MessageBoxOptions()
                    .withIconType(juce::MessageBoxIconType::WarningIcon)
                    .withTitle("Studio One import failed")
                    .withMessage(result.result.getErrorMessage()
                                 + "\n\nThe current project and original files were not replaced. "
                                   "A Studio One DAWproject export is the recommended alternative.")
                    .withButton("Choose DAWproject...")
                    .withButton("View Report")
                    .withButton("Cancel")
                    .withAssociatedComponent(this),
                [safe = juce::Component::SafePointer<MainComponent>(this)](int choice)
                {
                    if (safe == nullptr)
                        return;
                    if (choice == 1)
                        safe->beginImportDawProject();
                    else if (choice == 2)
                        safe->showLatestCompatibilityReport();
                });
        }
        else
            showLatestCompatibilityReport();
        return;
    }

    if (!openProjectFrom(result.package))
        return;
    transientCompatibilityReport = result.report;
    const auto notices =
        static_cast<int>(result.report.issues.size());
    setStatus(
        "Imported "
            + sourceArchive.getFullPathName()
            + " into "
            + result.package.getFullPathName()
            + (notices > 0
                   ? " with " + juce::String(notices)
                       + " compatibility notice"
                       + (notices == 1 ? "." : "s.")
                   : juce::String(".")),
        result.report.hasErrors());
    if (notices > 0)
        showLatestCompatibilityReport();
}

void MainComponent::beginExportDawProject()
{
    if (hasActiveRecordingTargets() || recordingFinalizationInProgress)
    {
        setStatus(
            "Stop and finalize recording before exporting DAWproject.",
            true);
        return;
    }
    if (exportInProgress)
    {
        setStatus(
            "Another save, import, or export is already in progress.",
            true);
        return;
    }

    const auto initial =
        (projectPackage.exists()
             ? projectPackage.getParentDirectory()
             : juce::File::getSpecialLocation(
                   juce::File::userMusicDirectory))
            .getChildFile(juce::File::createLegalFileName(project.name) + ".dawproject");
    fileChooser = std::make_unique<juce::FileChooser>(
        "Export DAWproject 1.0",
        initial,
        "*.dawproject",
        true,
        false,
        this);
    const auto chooserFlags = juce::FileBrowserComponent::saveMode
        | juce::FileBrowserComponent::canSelectFiles;
    fileChooser->launchAsync(
        chooserFlags,
        [safe = juce::Component::SafePointer<MainComponent>(this)](
            const auto& chooser)
        {
            if (safe == nullptr)
                return;
            const auto destination = chooser.getResult();
            safe->fileChooser.reset();
            if (destination != juce::File())
                safe->exportDawProjectTo(destination);
        });
}

void MainComponent::exportDawProjectTo(
    const juce::File& destinationArchive)
{
    exportInProgress = true;
    stopTimer();
    exportInputBlocker.setVisible(true);
    exportInputBlocker.toFront(false);
    exportInputBlocker.grabKeyboardFocus();
    const auto normalisedDestination =
        DawProjectIO::normaliseArchivePath(destinationArchive);
    const auto statePackage =
        normalisedDestination.getSiblingFile(
            normalisedDestination.getFileNameWithoutExtension()
            + ".export-state-" + juce::Uuid().toString()
            + ".studioduo");
    const auto resumePlayback = audioEngine.isPlaying();
    if (resumePlayback)
        audioEngine.pause();
    const auto finishExport = [&]
    {
        if (statePackage.exists())
            statePackage.deleteRecursively();
        if (resumePlayback)
            audioEngine.play();
        exportInputBlocker.setVisible(false);
        startTimerHz(30);
        exportInProgress = false;
    };
    const auto failPreparation =
        [&](const juce::String& code,
            const juce::String& objectPath,
            const juce::String& message)
    {
        CompatibilityReport report;
        report.format = "DAWproject 1.0";
        report.operation = "export";
        report.source = projectPackage.exists()
            ? projectPackage.getFullPathName()
            : juce::String("(unsaved Studio Duo project)");
        report.destination =
            normalisedDestination.getFullPathName();
        report.createdAt =
            juce::Time::getCurrentTime().toISO8601(true);
        report.issues.push_back({
            CompatibilitySeverity::error,
            code,
            objectPath,
            message
        });
        finishExport();
        recordCompatibilityReport(report);
        setStatus(message, true);
        showLatestCompatibilityReport();
    };
    auto exportProject = project;
    juce::String materializeWarning;
    juce::String error;
    if (!statePackage.createDirectory()
        || !materializePluginStateReferences(
            exportProject,
            projectPackage,
            statePackage,
            materializeWarning,
            error))
    {
        failPreparation(
            "export.state-staging",
            "/Project",
            error.isNotEmpty()
                ? error
                : juce::String(
                      "Could not create the temporary export state package."));
        return;
    }

    std::vector<CompatibilityIssue> preparationIssues;
    for (auto& capture : audioEngine.capturePluginStates(2000))
    {
        if (capture.insertId.isEmpty())
        {
            failPreparation(
                "export.device-state-capture",
                "/Project/Devices",
                capture.result.getErrorMessage());
            return;
        }
        auto* track = exportProject.findTrack(capture.trackId);
        if (track == nullptr)
            continue;
        const auto insert = std::find_if(
            track->inserts.begin(),
            track->inserts.end(),
            [&capture](const auto& candidate)
            {
                return candidate.id == capture.insertId;
            });
        if (insert == track->inserts.end())
            continue;
        if (capture.result.failed())
        {
            if (capture.preservePreviousState)
            {
                preparationIssues.push_back({
                    CompatibilitySeverity::warning,
                    "export.device-state-preserved",
                    "/Project/Structure/Track[" + capture.trackId
                        + "]/Device[" + capture.insertId + "]",
                    capture.result.getErrorMessage()
                });
                continue;
            }
            failPreparation(
                "export.device-state-capture",
                "/Project/Structure/Track[" + capture.trackId
                    + "]/Device[" + capture.insertId + "]",
                capture.name + ": "
                    + capture.result.getErrorMessage());
            return;
        }
        if (capture.state.isEmpty())
            continue;
        const auto reference = PluginStateStore::store(
            statePackage,
            capture.state,
            error);
        if (!reference.has_value())
        {
            failPreparation(
                "export.device-state-store",
                "/Project/Structure/Track[" + capture.trackId
                    + "]/Device[" + capture.insertId + "]",
                error);
            return;
        }
        insert->stateFile = reference->relativePath;
        insert->stateHash = reference->hash;
        insert->stateFormat =
            insert->format.containsIgnoreCase("CLAP")
            ? PluginStateFormat::clapPreset
            : PluginStateFormat::hostOpaque;
    }

    auto result = DawProjectIO::exportProject(
        exportProject,
        statePackage,
        normalisedDestination);
    result.report.source = projectPackage.exists()
        ? projectPackage.getFullPathName()
        : juce::String("(unsaved Studio Duo project)");
    if (materializeWarning.isNotEmpty())
    {
        result.report.issues.push_back({
            CompatibilitySeverity::warning,
            "export.device-state-materialization",
            "/Project",
            materializeWarning
        });
    }
    result.report.issues.insert(
        result.report.issues.end(),
        preparationIssues.begin(),
        preparationIssues.end());
    finishExport();
    recordCompatibilityReport(result.report);
    if (!result.succeeded())
    {
        setStatus(result.result.getErrorMessage(), true);
        showLatestCompatibilityReport();
        return;
    }
    const auto notices =
        static_cast<int>(result.report.issues.size());
    setStatus(
        "Exported "
            + result.archive.getFullPathName()
            + (notices > 0
                   ? " with " + juce::String(notices)
                       + " compatibility notice"
                       + (notices == 1 ? "." : "s.")
                   : juce::String(".")));
}

const CompatibilityReport*
MainComponent::latestCompatibilityReport() const noexcept
{
    if (transientCompatibilityReport.has_value())
        return &*transientCompatibilityReport;
    return project.compatibilityReports.empty()
        ? nullptr
        : &project.compatibilityReports.back();
}

void MainComponent::recordCompatibilityReport(
    const CompatibilityReport& report)
{
    transientCompatibilityReport = report;
    project.compatibilityReports.push_back(report);
    constexpr auto maximumReports = std::size_t { 50 };
    if (project.compatibilityReports.size() > maximumReports)
    {
        project.compatibilityReports.erase(
            project.compatibilityReports.begin(),
            project.compatibilityReports.begin()
                + static_cast<std::ptrdiff_t>(
                    project.compatibilityReports.size()
                    - maximumReports));
    }
    projectChanged();
}

void MainComponent::showLatestCompatibilityReport()
{
    const auto* report = latestCompatibilityReport();
    if (report == nullptr)
    {
        setStatus("No project compatibility report is available.", true);
        return;
    }
    juce::AlertWindow::showMessageBoxAsync(
        report->hasErrors()
            ? juce::MessageBoxIconType::WarningIcon
            : juce::MessageBoxIconType::InfoIcon,
        report->format + " compatibility report",
        report->toText());
}

void MainComponent::beginSaveCompatibilityReport()
{
    const auto* report = latestCompatibilityReport();
    if (report == nullptr)
    {
        setStatus("No project compatibility report is available.", true);
        return;
    }
    const auto reportCopy = *report;
    const auto directory = projectPackage.exists()
        ? projectPackage.getParentDirectory()
        : juce::File::getSpecialLocation(
              juce::File::userDocumentsDirectory);
    fileChooser = std::make_unique<juce::FileChooser>(
        "Save project compatibility report",
        directory.getChildFile(
            project.name + "-compatibility-report.json"),
        "*.json",
        true,
        false,
        this);
    const auto chooserFlags = juce::FileBrowserComponent::saveMode
        | juce::FileBrowserComponent::canSelectFiles;
    fileChooser->launchAsync(
        chooserFlags,
        [safe = juce::Component::SafePointer<MainComponent>(this),
         reportCopy](const auto& chooser)
        {
            if (safe == nullptr)
                return;
            auto destination = chooser.getResult();
            safe->fileChooser.reset();
            if (destination == juce::File())
                return;
            if (!destination.hasFileExtension("json"))
                destination = destination.withFileExtension("json");
            const auto result =
                DawProjectIO::saveCompatibilityReport(
                    reportCopy,
                    destination);
            if (result.failed())
            {
                safe->showError(
                    "Compatibility report save failed",
                    result.getErrorMessage());
                return;
            }
            safe->setStatus(
                "Saved compatibility report to "
                + destination.getFullPathName() + ".");
        });
}

void MainComponent::showSettings(bool showUpdates)
{
    if (settingsWindow != nullptr)
    {
        if (showUpdates)
        {
            if (auto* settings =
                    dynamic_cast<SettingsComponent*>(
                        settingsWindow->getContentComponent()))
                settings->showUpdates();
        }
        settingsWindow->toFront(true);
        return;
    }

    if (!showUpdates && !ensureAudioDeviceManager())
        logError("audio.settings", audioStartupError);
    if (!showUpdates && deviceManager != nullptr && !controlSurface.hardwareAvailable())
    {
        auto ready = juce::Result::ok();
#if JUCE_WINDOWS
        juce::XmlElement discovery("DEVICESETUP");
        discovery.setAttribute("deviceType", midiDeviceDiscoveryProbeType);
        ready = probeAudioDeviceSetup(discovery);
#endif
        if (ready.wasOk())
            juce::ignoreUnused(initialiseStartupMidi(nullptr));
        else
        {
            setStatus("MIDI discovery failed: " + ready.getErrorMessage(), true);
            logError("control-surface.discovery", ready.getErrorMessage());
        }
    }
    const auto settingsAudioSignature = deviceManager != nullptr
        ? audioDeviceConfigurationSignature(*deviceManager, controlSurface.hardwareAvailable()) : juce::String();
    auto settings = std::make_unique<SettingsComponent>(
        deviceManager.get(),
        updateService,
        preferences,
        pluginCatalog,
        [safe = juce::Component::SafePointer<MainComponent>(this)](
            const PluginCatalogEntry& entry)
        {
            if (safe != nullptr)
                safe->validatePlugin(entry);
        },
        [safe = juce::Component::SafePointer<
             MainComponent>(this)](
            const StudioThemePalette& palette)
        {
            if (safe != nullptr)
                safe->applyTheme(palette);
        },
        [safe = juce::Component::SafePointer<MainComponent>(this)]
        {
            if (safe != nullptr)
                safe->restartForUpdate();
        },
        showUpdates,
        audioStartupError,
        &controlSurface,
        [safe = juce::Component::SafePointer<MainComponent>(this)](const ControlSurfaceSettings& surfaceSettings)
        {
            return safe != nullptr ? safe->configureControlSurface(surfaceSettings)
                : juce::Result::fail("The workspace is no longer available.");
        },
        &commandManager,
        [safe = juce::Component::SafePointer<MainComponent>(this)]
        {
            if (safe != nullptr)
                safe->refreshWorkspaceCommands();
        });
    settings->setLookAndFeel(&theme);

    juce::DialogWindow::LaunchOptions options;
    options.content.setOwned(settings.release());
    options.dialogTitle = "Studio Duo Settings";
    options.dialogBackgroundColour = juce::Colour(StudioColours::panel);
    options.componentToCentreAround = this;
    options.escapeKeyTriggersCloseButton = true;
    options.useNativeTitleBar = true;
    options.resizable = true;
    settingsWindow.reset(options.create());
    settingsWindow->setResizeLimits(680, 520, 3000, 2000);
    settingsWindow->enterModalState(
        true,
        juce::ModalCallbackFunction::create(
            [safe = juce::Component::SafePointer<MainComponent>(this), settingsAudioSignature](
                int)
            {
                if (safe != nullptr)
                {
                    if (safe->preserveStartupAudioSetup && safe->deviceManager != nullptr
                        && safe->currentAudioDevice() != nullptr
                        && audioDeviceConfigurationSignature(*safe->deviceManager, safe->controlSurface.hardwareAvailable()) != settingsAudioSignature)
                    {
                        safe->preserveStartupAudioSetup = false;
                        if (const auto saved = safe->deviceManager->saveCurrentSetup(); saved.failed())
                            safe->setStatus(saved.getErrorMessage(), true);
                    }
                    safe->settingsWindow.reset();
                }
            }),
        false);
}

juce::Result MainComponent::configureControlSurface(const ControlSurfaceSettings& settings)
{
    if (hasActiveRecordingTargets() || recordingFinalizationInProgress || exportInProgress
        || calibratingReampRouteId.isNotEmpty())
        return juce::Result::fail("Stop recording, export or reamp calibration before changing control-surface ports.");
    const auto* output = deviceManager != nullptr ? deviceManager->getDefaultMidiOutput() : nullptr;
    if (const auto valid = validateControlSurfacePortUse(settings,
            deviceManager != nullptr && deviceManager->isMidiInputDeviceEnabled(settings.inputDeviceId),
            output != nullptr ? output->getIdentifier() : juce::String()); valid.failed())
        return valid;
    if (const auto saved = preferences.setControlSurfaceSettings(settings); saved.failed())
        return saved;
    audioEngine.setControlSurfaceInputReservation(settings.enabled() ? settings.inputDeviceId : juce::String());
    return controlSurface.configure(settings);
}

bool MainComponent::controlSurfaceCommandsAllowed() const
{
    return startupServicesAvailable && !startupHub.isVisible() && !audioInitialiseInFlight
        && !appShutdownPrepared && !exportInProgress && !recordingFinalizationInProgress
        && calibratingReampRouteId.isEmpty() && juce::Component::getNumCurrentlyModalComponents() == 0;
}

void MainComponent::pollControlSurface()
{
    if (!controlSurface.settings().enabled() || !controlSurface.hardwareAvailable())
        return;
    const auto* output = deviceManager != nullptr ? deviceManager->getDefaultMidiOutput() : nullptr;
    controlSurface.poll(controlSurfaceStateForProject(
            project, selectedTrackId, audioEngine.isPlaying(), hasActiveRecordingTargets()),
        juce::Time::getMillisecondCounterHiRes(), controlSurfaceCommandsAllowed(),
        deviceManager != nullptr && deviceManager->isMidiInputDeviceEnabled(controlSurface.settings().inputDeviceId),
        output != nullptr ? output->getIdentifier() : juce::String());
}

void MainComponent::handleControlSurfaceEvents(std::span<const ControlSurfaceEvent> events)
{
    using Type = ControlSurfaceEvent::Type;
    if (events.empty() || !controlSurfaceCommandsAllowed())
        return;
    if (events.front().type == Type::volume || events.front().type == Type::pan)
    {
        juce::String error;
        auto edit = prepareControlSurfaceMixEdit(project, events, audioEngine.positionSeconds(), error);
        if (!edit)
        {
            setStatus(error, true);
            return;
        }
        auto preview = pendingAutomationPreview;
        if (!edit->previews.empty())
        {
            auto merged = preview.targets();
            for (const auto& change : edit->previews)
            {
                const auto existing = std::find_if(merged.begin(), merged.end(),
                    [&](const auto& target) { return target.target == change.target; });
                if (existing != merged.end())
                {
                    existing->endSeconds = change.endSeconds;
                    existing->endValue = change.endValue;
                }
                else
                    merged.push_back(change);
            }
            if (const auto staged = preview.stage(std::move(merged)); staged.failed())
            {
                setStatus(staged.getErrorMessage(), true);
                return;
            }
        }
        if (edit->command && !perform(std::move(edit->command)))
            return;
        if (!edit->previews.empty())
        {
            pendingAutomationPreview = std::move(preview);
            setStatus("Control-surface automation preview ready to commit.");
        }
        return;
    }
    for (const auto& event : events)
    {
        if (event.projectId != project.id)
        {
            setStatus("Discarded a control-surface command for a replaced project.", true);
            continue;
        }
        switch (event.type)
        {
            case Type::play:
                if (!audioEngine.isPlaying()) togglePlayback();
                break;
            case Type::stop: stopTransportAndRecording(); break;
            case Type::record:
                if (!hasActiveRecordingTargets()) toggleRecording();
                break;
            case Type::select:
                if (project.findTrack(event.trackId) != nullptr) selectTrack(event.trackId);
                break;
            case Type::arm:
                if (timeline.onTrackArm) timeline.onTrackArm(event.trackId);
                break;
            case Type::solo:
                if (timeline.onTrackSolo) timeline.onTrackSolo(event.trackId);
                break;
            case Type::mute:
                if (timeline.onTrackMute) timeline.onTrackMute(event.trackId);
                break;
            case Type::loop:
                changeTransportState([](auto& state) { state.loopEnabled = !state.loopEnabled; });
                break;
            case Type::metronome:
                changeTransportState([](auto& state) { state.metronomeEnabled = !state.metronomeEnabled; });
                break;
            case Type::save: beginSaveProject(); break;
            case Type::undo: undo(); break;
            case Type::rewind:
            case Type::forward:
            {
                if (hasActiveRecordingTargets())
                {
                    setStatus("Stop recording before seeking from the control surface.", true);
                    break;
                }
                const auto position = audioEngine.positionSeconds();
                const auto meter = project.meterAt(position);
                const auto barBeats = static_cast<double>(meter.numerator) * 4.0 / meter.denominator;
                const auto beats = std::max(0.0, project.beatsAt(position) + (event.type == Type::forward ? barBeats : -barBeats));
                audioEngine.seekSeconds(project.secondsAtBeat(beats));
                break;
            }
            case Type::bankWhileTouched: setStatus("Release channel faders before changing the control-surface bank."); break;
            case Type::unavailableTarget: setStatus("The touched control-surface track was removed. Release its fader before continuing.", true); break;
            case Type::volume:
            case Type::pan: setStatus("A mixed control-surface command batch was rejected.", true); break;
        }
    }
}

void MainComponent::applyTheme(
    const StudioThemePalette& palette)
{
    const auto previous = theme.palette();
    if (previous == palette)
        return;
    theme.applyPalette(palette);
    StudioTheme::recolourComponentTree(
        *this,
        previous,
        palette);
    sendLookAndFeelChange();
    repaint();
    if (auto* window =
            findParentComponentOfClass<
                juce::DocumentWindow>())
    {
        window->setBackgroundColour(
            juce::Colour(
                StudioColours::window));
        window->repaint();
    }
    if (settingsWindow != nullptr)
    {
        settingsWindow->setBackgroundColour(
            juce::Colour(
                StudioColours::panel));
        StudioTheme::recolourComponentTree(
            *settingsWindow,
            previous,
            palette);
        settingsWindow->sendLookAndFeelChange();
        settingsWindow->repaint();
    }
    if (userGuideWindow != nullptr)
    {
        userGuideWindow->setBackgroundColour(
            juce::Colour(
                StudioColours::panel));
        StudioTheme::recolourComponentTree(
            *userGuideWindow,
            previous,
            palette);
        userGuideWindow->sendLookAndFeelChange();
        userGuideWindow->repaint();
    }
}

void MainComponent::showHelpMenu()
{
    juce::PopupMenu menu;
    menu.addItem(1, "User Guide");
    menu.addItem(2, "Startup diagnostics");
    menu.showMenuAsync(
        juce::PopupMenu::Options()
            .withTargetComponent(helpButton),
        [safe = juce::Component::SafePointer<
             MainComponent>(this)](int result)
        {
            if (safe != nullptr)
            {
                if (result == 1)
                    safe->openUserGuide();
                else if (result == 2)
                    juce::NullCheckedInvocation::invoke(safe->onShowStartupDiagnostics);
            }
        });
}

void MainComponent::openUserGuide()
{
    if (userGuideWindow != nullptr)
    {
        userGuideWindow->toFront(true);
        return;
    }
    auto guide =
        std::make_unique<UserGuideComponent>();
    guide->setLookAndFeel(&theme);

    juce::DialogWindow::LaunchOptions options;
    options.content.setOwned(guide.release());
    options.dialogTitle =
        "Studio Duo User Guide";
    options.dialogBackgroundColour =
        juce::Colour(StudioColours::panel);
    options.componentToCentreAround = this;
    options.escapeKeyTriggersCloseButton = true;
    options.useNativeTitleBar = true;
    options.resizable = true;
    userGuideWindow.reset(options.create());
    userGuideWindow->enterModalState(
        true,
        juce::ModalCallbackFunction::create(
            [safe = juce::Component::SafePointer<
                 MainComponent>(this)](int)
            {
                if (safe != nullptr)
                    safe->userGuideWindow.reset();
            }),
        false);
}

void MainComponent::requestStartupHub()
{
    if (startupHub.isVisible())
        return;
    if (hasActiveRecordingTargets()
        || recordingFinalizationInProgress
        || audioEngine.isRecording())
    {
        showError(
            "Cannot return to the main menu",
            "Stop and finalize the current recording before leaving the project.");
        return;
    }
    const auto projectHasNeverBeenSaved =
        !projectPackage.exists();
    if (!dirty
        && !projectHasNeverBeenSaved)
    {
        leaveProjectForStartupHub();
        return;
    }
    juce::AlertWindow::showAsync(
        juce::MessageBoxOptions()
            .withIconType(
                juce::MessageBoxIconType::QuestionIcon)
            .withTitle(
                "Return to the main menu?")
            .withMessage(
                projectHasNeverBeenSaved
                    ? "This project has not been saved. Save it before returning "
                      "to the startup menu, return without saving, or keep working."
                    : "This project has unsaved changes. Save it before returning "
                      "to the startup menu, return without saving, or keep working.")
            .withButton("Save and Return")
            .withButton(
                "Return Without Saving")
            .withButton("Cancel")
            .withAssociatedComponent(this),
        [safe = juce::Component::SafePointer<
             MainComponent>(this)](int result)
        {
            if (safe == nullptr)
                return;
            if (result == 1)
            {
                safe->returnToStartupHubAfterSave =
                    true;
                safe->beginSaveProject();
            }
            else if (result == 2)
            {
                safe->leaveProjectForStartupHub();
            }
        });
}

void MainComponent::leaveProjectForStartupHub()
{
    controlSurface.discardPendingCommands();
    audioEngine.stop();
    if (projectPackage.exists())
    {
        ProjectFile::clearReducedIsolationMarker(
            projectPackage);
    }
    project =
        ProjectTemplates::createBlankSong();
    projectPackage = juce::File();
    transientCompatibilityReport.reset();
    reducedIsolationMarkerSignature.clear();
    activeAutomationGesture.reset();
    pendingAutomationPreview.reset();
    commandStack.clear();
    selectedClipId.clear();
    copiedClipId.clear();
    selectedTrackId = project.tracks.empty()
        ? juce::String()
        : project.tracks.front().id;
    tempoSlider.setValue(
        project.tempo,
        juce::dontSendNotification);
    loopButton.setToggleState(
        project.loopEnabled,
        juce::dontSendNotification);
    dirty = false;
    selectTrack(selectedTrackId);
    projectChanged(false, false);
    showStartupHub();
}

void MainComponent::showStartupHub(
    const juce::String& message,
    bool error)
{
    startupHub.refresh();
    startupHub.setStatus(message, error);
    startupHub.setVisible(true);
    resized();
    startupHub.toFront(false);
    startupHub.grabKeyboardFocus();
}

void MainComponent::restartForUpdate()
{
    if (exportInProgress)
    {
        showError(
            "Update cannot start yet",
            "Wait for the current save or render to finish, then restart "
            "to install the update.");
        return;
    }

    const auto result = updateService.launchReadyUpdate();
    if (result.failed())
    {
        showError(
            "Update could not start",
            result.getErrorMessage());
        return;
    }

    if (auto* application =
            juce::JUCEApplication::getInstance())
        application->systemRequestedQuit();
}

void MainComponent::updateStateChanged(
    const UpdateSnapshot& snapshot)
{
    latestUpdateSnapshot = snapshot;
    maybePromptForUpdate();
}

void MainComponent::maybePromptForUpdate()
{
    if (appShutdownPrepared
        || updatePromptVisible
        || latestUpdateSnapshot.availableVersion.isEmpty())
        return;

    const auto version =
        latestUpdateSnapshot.availableVersion;
    if ((latestUpdateSnapshot.phase == UpdatePhase::available
         || latestUpdateSnapshot.phase == UpdatePhase::downloading
         || latestUpdateSnapshot.phase == UpdatePhase::failed)
        && lastAvailabilityPromptVersion != version)
    {
        lastAvailabilityPromptVersion = version;
        updatePromptVisible = true;
        const auto message =
            "Studio Duo "
            + version
            + " is available. "
            + (latestUpdateSnapshot.phase == UpdatePhase::failed
                   ? "The automatic download did not finish: "
                         + latestUpdateSnapshot.message
                         + " Open Settings to retry."
                   : latestUpdateSnapshot.automaticDownloads
                   ? "It is downloading in the background. "
                     "Open Settings to view progress or change this preference."
                   : "Open Settings to download it without leaving the app.");
        juce::AlertWindow::showAsync(
            juce::MessageBoxOptions()
                .withIconType(
                    juce::MessageBoxIconType::InfoIcon)
                .withTitle("Studio Duo update available")
                .withMessage(message)
                .withButton("Open Settings")
                .withButton("Later")
                .withAssociatedComponent(this),
            [safe = juce::Component::SafePointer<MainComponent>(this)](
                int result)
            {
                if (safe == nullptr)
                    return;
                safe->updatePromptVisible = false;
                if (result == 1)
                {
                    safe->showSettings(true);
                    return;
                }
                callAfterDelaySafely(
                    5000,
                    [safe]
                    {
                        if (safe != nullptr)
                            safe->maybePromptForUpdate();
                    });
            });
        return;
    }

    if (latestUpdateSnapshot.phase == UpdatePhase::ready
        && lastReadyPromptVersion != version)
    {
        lastReadyPromptVersion = version;
        updatePromptVisible = true;
        juce::AlertWindow::showAsync(
            juce::MessageBoxOptions()
                .withIconType(
                    juce::MessageBoxIconType::InfoIcon)
                .withTitle("Studio Duo update ready")
                .withMessage(
                    "Studio Duo "
                    + version
                    + " is downloaded and verified. Restart now to install "
                      "it, or keep working and restart later.")
                .withButton("Restart and Update")
                .withButton("Settings")
                .withButton("Later")
                .withAssociatedComponent(this),
            [safe = juce::Component::SafePointer<MainComponent>(this)](
                int result)
            {
                if (safe == nullptr)
                    return;
                safe->updatePromptVisible = false;
                if (result == 1)
                    safe->restartForUpdate();
                else if (result == 2)
                    safe->showSettings(true);
            });
    }
}

void MainComponent::saveProjectTo(const juce::File& package)
{
    auto afterSave = std::move(actionAfterSuccessfulSave);
    actionAfterSuccessfulSave = {};
    const auto returnToHubOnSuccess =
        returnToStartupHubAfterSave;
    returnToStartupHubAfterSave = false;
    if (exportInProgress)
    {
        setStatus("Another save or render is already in progress.", true);
        return;
    }
    exportInProgress = true;
    shutdownRequestedDuringExport = false;
    stopTimer();
    exportInputBlocker.setVisible(true);
    exportInputBlocker.toFront(false);
    exportInputBlocker.grabKeyboardFocus();
    const auto finishSave = [this]
    {
        exportInputBlocker.setVisible(false);
        startTimerHz(30);
        exportInProgress = false;
    };

    const auto normalised = ProjectFile::normalisePackagePath(package);
    auto projectToSave = project;

    const auto resumePlayback = audioEngine.isPlaying();
    if (resumePlayback)
        audioEngine.pause();
    auto stateWarning = juce::String();
    for (auto& capture : audioEngine.capturePluginStates(2000))
    {
        if (capture.insertId.isEmpty())
        {
            if (resumePlayback)
                audioEngine.play();
            finishSave();
            showError("Project save failed",
                      capture.result.getErrorMessage());
            return;
        }
        auto* track = projectToSave.findTrack(capture.trackId);
        if (track == nullptr)
            continue;
        const auto insert = std::find_if(
            track->inserts.begin(),
            track->inserts.end(),
            [&capture](const auto& candidate)
            {
                return candidate.id == capture.insertId;
            });
        if (insert == track->inserts.end())
            continue;
        if (capture.result.failed())
        {
            if (capture.preservePreviousState)
            {
                stateWarning = capture.name
                    + ": "
                    + capture.result.getErrorMessage();
                continue;
            }
            if (resumePlayback)
                audioEngine.play();
            finishSave();
            showError(
                "Project save failed",
                capture.name
                    + ": "
                    + capture.result.getErrorMessage());
            return;
        }
        if (capture.state.isEmpty())
            continue;

        juce::String stateError;
        const auto reference = PluginStateStore::store(
            normalised,
            capture.state,
            stateError);
        if (!reference.has_value())
        {
            if (resumePlayback)
                audioEngine.play();
            finishSave();
            showError("Project save failed", stateError);
            return;
        }
        insert->stateFile = reference->relativePath;
        insert->stateHash = reference->hash;
        insert->stateFormat =
            insert->format.containsIgnoreCase("CLAP")
            ? PluginStateFormat::clapPreset
            : PluginStateFormat::hostOpaque;
    }

    juce::String materializeError;
    if (!materializePluginStateReferences(
            projectToSave,
            projectPackage,
            normalised,
            stateWarning,
            materializeError))
    {
        if (resumePlayback)
            audioEngine.play();
        finishSave();
        showError("Project save failed", materializeError);
        return;
    }

    const auto result = ProjectFile::save(projectToSave, normalised);
    if (result.failed())
    {
        if (resumePlayback)
            audioEngine.play();
        finishSave();
        showError("Project save failed", result.getErrorMessage());
        return;
    }
    juce::String verificationError;
    const auto verified = ProjectFile::load(
        normalised,
        verificationError);
    if (!verified.has_value()
        || verified->id != projectToSave.id)
    {
        if (resumePlayback)
            audioEngine.play();
        finishSave();
        showError(
            "Project save failed",
            verificationError.isNotEmpty()
                ? verificationError
                : juce::String(
                      "The saved project did not pass revalidation."));
        return;
    }

    applyPluginStateReferences(projectToSave, project);
    project.name = projectToSave.name;
    projectPackage = normalised;
    reducedIsolationMarkerSignature.clear();
    updateReducedIsolationMarker();
    dirty = false;
    projectLabel.setProjectName(project.name, dirty);
    if (resumePlayback)
        audioEngine.play();
    finishSave();
    juce::String recentWarning;
    if (const auto recentResult =
            preferences.recordRecentProject(
                projectPackage,
                project.name);
        recentResult.failed())
    {
        recentWarning =
            " Recent Projects could not be updated: "
            + recentResult.getErrorMessage();
        logError(
            "preferences.recent-projects",
            recentResult.getErrorMessage());
    }
    setStatus(
        "Saved "
            + projectPackage.getFullPathName()
            + (stateWarning.isNotEmpty()
                   ? " (preserved prior state: " + stateWarning + ")"
                   : juce::String())
            + recentWarning,
        recentWarning.isNotEmpty());
    if (returnToHubOnSuccess)
        leaveProjectForStartupHub();
    else if (afterSave)
        afterSave();
}

bool MainComponent::captureCurrentPluginStates(
    const std::vector<juce::String>& trackIds,
    juce::String& error)
{
    const auto needsProcessorState = std::any_of(
        trackIds.cbegin(),
        trackIds.cend(),
        [this](const auto& trackId)
        {
            const auto* track = project.findTrack(trackId);
            return track != nullptr && !track->inserts.empty();
        });
    if (!needsProcessorState)
        return true;
    if (!projectPackage.exists())
    {
        error = "Save the project before capturing processor state.";
        return false;
    }
    const auto capturedProjectId = project.id;
    const auto capturedPackage = projectPackage;
    const auto capturedRevision = projectRevision;
    const auto previousStatuses = audioEngine.pluginRuntimeStatuses();
    std::map<juce::String, juce::String> capturedIdentifiers;
    for (const auto& trackId : trackIds)
        if (const auto* track = project.findTrack(trackId))
            for (const auto& insert : track->inserts)
                capturedIdentifiers.emplace(insert.id, insert.pluginIdentifier);
    auto captures = audioEngine.capturePluginStates(2000, trackIds);
    if (project.id != capturedProjectId || projectPackage != capturedPackage || projectRevision != capturedRevision)
    {
        error = "The project changed during processor state capture. Retry the operation.";
        return false;
    }
    for (const auto& capture : captures)
    {
        if (capture.insertId.isEmpty())
        {
            error = capture.result.getErrorMessage();
            return false;
        }
        if (std::find(trackIds.cbegin(), trackIds.cend(), capture.trackId) == trackIds.cend())
            continue;
        const auto* track = project.findTrack(capture.trackId);
        const auto* insert = track != nullptr ? PluginRack::find(track->inserts, capture.insertId) : nullptr;
        const auto expected = capturedIdentifiers.find(capture.insertId);
        if (insert == nullptr || expected == capturedIdentifiers.cend()
            || insert->pluginIdentifier != expected->second)
        {
            error = "A processor changed during state capture. Retry the operation.";
            return false;
        }
    }
    for (auto& capture : captures)
    {
        if (capture.insertId.isEmpty())
        {
            error = capture.result.getErrorMessage();
            return false;
        }
        if (std::find(trackIds.cbegin(),
                      trackIds.cend(),
                      capture.trackId) == trackIds.cend())
            continue;
        if (capture.result.failed())
        {
            const auto prior = std::find_if(previousStatuses.begin(), previousStatuses.end(),
                [&](const auto& state) { return state.insertId == capture.insertId; });
            if (capture.preservePreviousState && prior != previousStatuses.end()
                && prior->state != StudioAudioEngine::PluginRuntimeStatus::State::ready)
            {
                logError("plugin-state.capture", capture.name + ": " + capture.result.getErrorMessage()
                    + " Retaining the previously stored processor state.");
                setStatus("Retained saved state for unavailable processor: " + capture.name);
                continue;
            }
            error = capture.name
                + ": "
                + capture.result.getErrorMessage();
            return false;
        }
        if (capture.state.isEmpty())
            continue;

        auto* track = project.findTrack(capture.trackId);
        if (track == nullptr)
            continue;
        const auto insert = std::find_if(
            track->inserts.begin(),
            track->inserts.end(),
            [&capture](const auto& candidate)
            {
                return candidate.id == capture.insertId;
            });
        if (insert == track->inserts.end())
            continue;

        const auto reference = PluginStateStore::store(
            projectPackage,
            capture.state,
            error);
        if (!reference.has_value())
            return false;
        insert->stateFile = reference->relativePath;
        insert->stateHash = reference->hash;
        insert->stateFormat =
            insert->format.containsIgnoreCase("CLAP")
            ? PluginStateFormat::clapPreset
            : PluginStateFormat::hostOpaque;
    }
    return true;
}

bool MainComponent::materializePluginStateReferences(
    Project& projectToSave,
    const juce::File& sourcePackage,
    const juce::File& destinationPackage,
    juce::String& warning,
    juce::String& error) const
{
    const auto appendWarning = [&warning](const juce::String& value)
    {
        if (value.isEmpty())
            return;
        if (warning.isNotEmpty())
            warning << "; ";
        warning << value;
    };
    const auto materializeInsert = [&](PluginInsert& insert)
    {
        if (insert.stateFile.isEmpty() && insert.stateHash.isEmpty())
            return true;
        juce::String stateError;
        if (PluginStateStore::materialize(
                sourcePackage,
                destinationPackage,
                { insert.stateFile, insert.stateHash },
                stateError))
            return true;

        juce::MemoryBlock sourceState;
        juce::String sourceError;
        if (PluginStateStore::load(
                sourcePackage,
                { insert.stateFile, insert.stateHash },
                sourceState,
                sourceError))
        {
            error = (insert.name.isNotEmpty()
                         ? insert.name
                         : juce::String("Plugin"))
                + ": "
                + stateError;
            return false;
        }

        appendWarning(
            (insert.name.isNotEmpty()
                 ? insert.name
                 : juce::String("Plugin"))
            + ": discarded unavailable prior state");
        insert.stateFile.clear();
        insert.stateHash.clear();
        return true;
    };

    for (auto& track : projectToSave.tracks)
        for (auto& insert : track.inserts)
            if (!materializeInsert(insert))
                return false;
    for (auto& snapshot : projectToSave.toneSnapshots)
        for (auto& insert : snapshot.inserts)
            if (!materializeInsert(insert))
                return false;
    for (auto& snapshot : projectToSave.mixerSnapshots)
        for (auto& track : snapshot.tracks)
            for (auto& insert : track.inserts)
                if (!materializeInsert(insert))
                    return false;
    return true;
}

bool MainComponent::openProjectFrom(
    const juce::File& package)
{
    juce::String error;
    auto opened = ProjectFile::loadForOpen(package, error);
    if (!opened.has_value())
    {
        showError("Project open failed", error);
        return false;
    }

    if (hasActiveRecordingTargets() || recordingFinalizationInProgress)
    {
        setStatus("Stop and finalize the current recording before opening a project.", true);
        return false;
    }
    audioEngine.stop();
    projectPackage = ProjectFile::normalisePackagePath(package);
    reducedIsolationMarkerSignature.clear();
    const auto recoveryInsertIds =
        ProjectFile::reducedIsolationMarker(projectPackage);
    auto recoveredInProcess = false;
    for (auto& track : opened->project.tracks)
    {
        for (auto& insert : track.inserts)
        {
            if (!insert.bundledDevice
                && insert.bridgeMode != PluginBridgeMode::sandboxed
                && std::find(recoveryInsertIds.cbegin(),
                             recoveryInsertIds.cend(),
                             insert.id) != recoveryInsertIds.cend())
            {
                insert.recoveryDisabled = true;
                recoveredInProcess = true;
            }
        }
    }
    controlSurface.discardPendingCommands();
    project = std::move(opened->project);
    transientCompatibilityReport.reset();
    activeAutomationGesture.reset();
    pendingAutomationPreview.reset();
    commandStack.clear();
    selectedClipId.clear();
    copiedClipId.clear();
    selectedTrackId = project.tracks.empty() ? juce::String() : project.tracks.front().id;
    tempoSlider.setValue(project.tempo, juce::dontSendNotification);
    loopButton.setToggleState(project.loopEnabled, juce::dontSendNotification);
    dirty = opened->recovered;
    selectTrack(selectedTrackId);
    projectChanged(false, false);
    auto status = opened->recovered
        ? "Recovered unsaved changes from "
            + projectPackage.getFullPathName()
        : "Opened " + projectPackage.getFullPathName();
    if (recoveredInProcess)
        status += " In-process plugins are disabled until explicitly reloaded.";
    if (opened->warning.isNotEmpty())
        status += " " + opened->warning;
    auto recentProjectWarning = false;
    if (const auto recentResult =
            preferences.recordRecentProject(
                projectPackage,
                project.name,
                opened->recovered
                    ? juce::Time::getCurrentTime()
                    : projectPackage
                          .getChildFile(
                              "manifest.json")
                          .getLastModificationTime());
        recentResult.failed())
    {
        recentProjectWarning = true;
        status +=
            " Recent Projects could not be updated: "
            + recentResult.getErrorMessage();
        logError(
            "preferences.recent-projects",
            recentResult.getErrorMessage());
    }
    startupHub.setVisible(false);
    resized();
    repaint();
    setStatus(status,
              opened->recovered
                  || recoveredInProcess
                  || opened->warning.isNotEmpty()
                  || recentProjectWarning);
    return true;
}

void MainComponent::importAudioFile(const juce::File& source)
{
    juce::String error;
    const auto duration = audioEngine.audioFileDuration(source, error);
    if (!duration.has_value())
    {
        showError("Audio import failed", error);
        return;
    }

    auto* destination = project.findTrack(selectedTrackId);
    if (destination == nullptr || destination->type != TrackType::audio)
        destination = recordingTrack();
    if (destination == nullptr)
    {
        showError("Audio import failed", "Add an audio track before importing audio.");
        return;
    }

    AudioClip clip;
    clip.name = source.getFileNameWithoutExtension();
    clip.sourceFile = source;
    clip.sourceHash = juce::SHA256(source).toHexString();
    clip.startSeconds = audioEngine.positionSeconds();
    clip.durationSeconds = *duration;
    clip.sourceLengthSeconds = *duration;
    clip.sourceRangeEndSeconds = *duration;
    clip.colour = destination->colour;

    const auto clipId = clip.id;
    if (perform(std::make_unique<AddClipCommand>(destination->id, clip)))
        selectClip(destination->id, clipId);
}

void MainComponent::exportMixTo(const juce::File& destination,
                               MixExportSettings settings)
{
    startOfflineExport(destination, std::move(settings));
}

void MainComponent::startOfflineExport(
    const juce::File& destination, MixExportSettings settings,
    std::optional<SpectrumGifSettings> spectrum, const juce::String& trackId)
{
    if (exportInProgress)
    {
        setStatus("A render is already in progress.", true);
        return;
    }
    if (hasActiveRecordingTargets()
        || audioEngine.isRecording()
        || recordingFinalizationInProgress)
    {
        showError("Export unavailable", "Stop and finalize recording before exporting audio.");
        return;
    }
    juce::String rangeError;
    const auto validation = AudioExport::validate(settings.audio);
    const auto range = RenderEngine::resolveRange(project, settings, rangeError);
    if (validation.failed() || !range)
    {
        showError("Export unavailable",
                  validation.failed() ? validation.getErrorMessage() : rangeError);
        return;
    }
    auto exportProject = project;
    auto renderSettings = settings;
    if (spectrum)
    {
        if (const auto valid = SpectrumGif::validate(*spectrum); valid.failed())
        {
            showError("Export unavailable", valid.getErrorMessage());
            return;
        }
        if (trackId.isNotEmpty())
        {
            const auto isolated = ArrangementRender::prepareTrackExport(project, trackId, rangeError);
            if (!isolated)
            {
                showError("Export unavailable", rangeError);
                return;
            }
            exportProject = *isolated;
        }
        renderSettings.range = MixExportRange::custom;
        renderSettings.startSeconds = range->startSeconds;
        renderSettings.endSeconds = range->endSeconds;
        lastSpectrumExportSettings.render = settings;
        lastSpectrumExportSettings.gif = *spectrum;
        lastSpectrumExportSettings.trackId = trackId;
    }
    else
        lastMixExportSettings = settings;
    const auto description = spectrum
        ? "spectrum GIF (" + juce::String(spectrum->width) + " x " + juce::String(spectrum->height)
            + ", " + juce::String(spectrum->framesPerSecond) + " fps)"
        : AudioExport::description(settings.audio);
    const auto canceled = std::make_shared<std::atomic<bool>>(false);
    exportInputBlocker.onCancel = spectrum ? std::function<void()>([this, canceled]
    {
        canceled->store(true, std::memory_order_release);
        setStatus("Canceling spectrum export after the current render step...");
    }) : std::function<void()> {};
    exportInProgress = true;
    shutdownRequestedDuringExport = false;
    stopTimer();
    exportInputBlocker.setVisible(true);
    exportInputBlocker.toFront(false);
    exportInputBlocker.grabKeyboardFocus();
    setStatus("Rendering " + destination.getFileName() + "...");
    for (auto& track : exportProject.tracks)
        for (auto& insert : track.inserts)
        {
            if (insert.isContainer())
                continue;
            insert.missing = !insert.bundledDevice
                && !pluginCatalog.descriptionForIdentifier(
                        insert.pluginIdentifier)
                        .has_value();
            if (!insert.missing && insert.stateFile.isNotEmpty())
            {
                juce::MemoryBlock state;
                juce::String stateError;
                insert.missing = !projectPackage.exists()
                    || !PluginStateStore::load(
                        projectPackage,
                        { insert.stateFile, insert.stateHash },
                        state,
                        stateError);
            }
        }

    auto renderRequests = pluginRuntimeRequests(exportProject);
    const auto resumePlayback = audioEngine.isPlaying();
    const auto resumePosition = audioEngine.positionSeconds();
    if (resumePlayback)
        audioEngine.pause();
    const auto restoreLiveTransport =
        [this, resumePlayback, resumePosition]
        {
            if (!resumePlayback)
                return;
            audioEngine.seekSeconds(resumePosition);
            audioEngine.play();
        };
    std::vector<juce::String> captureTracks;
    if (spectrum && trackId.isNotEmpty())
        for (const auto& request : renderRequests)
            if (std::find(captureTracks.begin(), captureTracks.end(), request.trackId) == captureTracks.end())
                captureTracks.push_back(request.trackId);
    std::vector<StudioAudioEngine::PluginStateCapture> captures;
    if (!spectrum || !renderRequests.empty())
        captures = audioEngine.capturePluginStates(2000, captureTracks);
    for (const auto& capture : captures)
    {
        if (capture.insertId.isEmpty())
        {
            restoreLiveTransport();
            finishExport(
                destination,
                juce::Result::fail(
                    capture.result.getErrorMessage()),
                description);
            return;
        }
        const auto request = std::find_if(
            renderRequests.begin(),
            renderRequests.end(),
            [&capture](const auto& candidate)
            {
                return candidate.insertId == capture.insertId;
            });
        if (request == renderRequests.end())
            continue;
        if (capture.result.failed())
        {
            if (capture.preservePreviousState)
                continue;
            restoreLiveTransport();
            finishExport(
                destination,
                juce::Result::fail(
                    capture.name
                    + ": "
                    + capture.result.getErrorMessage()),
                description);
            return;
        }
        request->state = capture.state;
        request->missing = false;
    }
    restoreLiveTransport();

    const auto safe =
        juce::Component::SafePointer<MainComponent>(this);
    auto renderEngine =
        std::make_shared<StudioAudioEngine>();
    exportWorker.addJob(
        [safe,
         renderEngine,
         projectForExport = std::move(exportProject),
         destination,
         settingsForExport = renderSettings,
         spectrum,
         description,
         canceled,
         requestsForExport = std::move(renderRequests)]() mutable
        {
            const auto result = [&]
            {
                if (!spectrum)
                    return RenderEngine::exportMix(*renderEngine, projectForExport, destination,
                                                   settingsForExport, std::move(requestsForExport));
                if (canceled->load(std::memory_order_acquire))
                    return juce::Result::fail("Spectrum GIF export was canceled.");
                juce::AudioBuffer<float> audio;
                if (const auto rendered = RenderEngine::renderMix(*renderEngine, projectForExport, audio,
                        settingsForExport, std::move(requestsForExport)); rendered.failed())
                    return rendered;
                int lastPercent = -1;
                return SpectrumGif::write(audio, settingsForExport.audio.sampleRate, destination, *spectrum,
                    [safe, canceled, &lastPercent](double progress)
                    {
                        if (canceled->load(std::memory_order_acquire))
                            return false;
                        const auto percent = static_cast<int>(progress * 100.0);
                        if (percent != lastPercent)
                        {
                            lastPercent = percent;
                            juce::MessageManager::callAsync([safe, percent]
                            {
                                if (safe != nullptr && safe->exportInProgress)
                                    safe->setStatus("Encoding spectrum GIF: " + juce::String(percent) + "% (Esc to cancel)");
                            });
                        }
                        return true;
                    });
            }();
            juce::MessageManager::callAsync(
                [safe, renderEngine, destination, result, description]
                {
                    renderEngine->shutdown();
                    if (safe == nullptr)
                        return;
                    safe->finishExport(destination, result, description);
                });
        });
}

void MainComponent::finishExport(
    const juce::File& destination,
    const juce::Result& result,
    const juce::String& description)
{
    exportInputBlocker.onCancel = {};
    exportInputBlocker.setVisible(false);
    startTimerHz(30);
    exportInProgress = false;
    const auto quitAfterExport = shutdownRequestedDuringExport;
    shutdownRequestedDuringExport = false;
    if (result.failed())
    {
        showError("Export failed", result.getErrorMessage());
    }
    else
    {
        setStatus(
            "Exported " + description + " to "
            + destination.getFullPathName());
    }
    if (quitAfterExport)
    {
        juce::MessageManager::callAsync(
            []
            {
                if (auto* app =
                        juce::JUCEApplicationBase::getInstance())
                    app->systemRequestedQuit();
            });
    }
}

void MainComponent::togglePlayback()
{
    if (recordingFinalizationInProgress)
    {
        setStatus("Wait for the recorded WAVs to finish saving.", true);
        return;
    }

    if (hasActiveRecordingTargets())
    {
        stopTransportAndRecording();
        return;
    }

    if (audioEngine.isPlaying())
    {
        audioEngine.pause();
        return;
    }

    if (audioEngine.pluginRuntimeTransitionPending())
    {
        playAfterRuntimeTransition = true;
        lastTransportStartWasRecording = false;
        setStatus("Waiting for sandboxed plugins to become ready.", true);
        return;
    }

    lastTransportStartWasRecording = false;
    audioEngine.play();
}

void MainComponent::toggleTransportShortcut()
{
    if (hasActiveRecordingTargets() || audioEngine.isPlaying() || recordingFinalizationInProgress
        || !lastTransportStartWasRecording)
    {
        togglePlayback();
        return;
    }
    toggleRecording();
}

void MainComponent::toggleRecording()
{
    if (recordingFinalizationInProgress)
    {
        setStatus("Wait for the previous WAV to finish saving.", true);
        return;
    }

    if (hasActiveRecordingTargets())
    {
        finishRecording();
        return;
    }

    lastTransportStartWasRecording = true;
    if (midiEditor.isShowingDrumPads())
    {
        const auto* track = project.findTrack(selectedTrackId);
        if (track != nullptr && !track->armed
            && (track->type == TrackType::midi || track->type == TrackType::instrument))
        {
            const auto before = TrackMixState::fromTrack(*track);
            auto after = before;
            after.armed = true;
            if (!perform(std::make_unique<SetTrackMixCommand>(track->id, before, after)))
                return;
        }
    }

    auto parentIds = project.armedAudioParentTrackIds();
    std::vector<juce::String> midiTrackIds;
    for (const auto& track : project.tracks)
    {
        if (track.parentTrackId.isEmpty()
            && track.armed
            && project.isTrackActive(track.id) && !project.isTrackFrozen(track.id)
            && (track.type == TrackType::midi
                || track.type == TrackType::instrument))
            midiTrackIds.push_back(track.id);
    }
    if (parentIds.empty() && midiTrackIds.empty())
    {
        const auto* selected = project.findTrack(selectedTrackId);
        if (selected != nullptr && selected->type == TrackType::audio
            && project.isTrackActive(selected->id) && !project.isTrackFrozen(selected->id))
        {
            const auto parentId = selected->parentTrackId.isNotEmpty()
                ? selected->parentTrackId
                : selected->id;
            if (project.findTrack(parentId) != nullptr)
                parentIds.push_back(parentId);
        }
        else if (selected != nullptr
                 && selected->parentTrackId.isEmpty()
                 && project.isTrackActive(selected->id) && !project.isTrackFrozen(selected->id)
                 && (selected->type == TrackType::midi
                     || selected->type == TrackType::instrument))
        {
            midiTrackIds.push_back(selected->id);
        }
    }

    if (parentIds.empty() && midiTrackIds.empty())
    {
        showError(
            "Recording unavailable",
            "Arm or select an audio, MIDI, or instrument track first.");
        return;
    }

    juce::String trackLimitError;
    if (!project.canAddTracks(parentIds.size(), trackLimitError))
    {
        showError("Recording unavailable", trackLimitError);
        return;
    }
    auto folder = juce::File();
    if (!parentIds.empty())
    {
        folder = projectPackage.exists()
            ? projectPackage.getChildFile("media")
            : juce::File::getSpecialLocation(
                  juce::File::userMusicDirectory)
                  .getChildFile("Studio Duo Recordings");
        if (const auto folderResult = folder.createDirectory();
            folderResult.failed())
        {
            showError(
                "Recording unavailable",
                folderResult.getErrorMessage());
            return;
        }
    }

    const auto timestamp = juce::Time::getCurrentTime().formatted("%Y%m%d-%H%M%S");
    std::vector<ActiveRecordingTarget> targets;
    std::vector<StudioAudioEngine::RecordingRequest> requests;
    targets.reserve(parentIds.size());
    requests.reserve(parentIds.size());
    for (std::size_t index = 0; index < parentIds.size(); ++index)
    {
        const auto* parent = project.findTrack(parentIds[index]);
        if (parent == nullptr)
        {
            showError("Recording unavailable", "An armed recording track is no longer available.");
            return;
        }

        ActiveRecordingTarget target;
        target.parentTrackId = parent->id;
        target.versionTrack = makeRecordingVersionTrack(*parent);
        const auto* reampRoute = project.reampRouteForReturn(parent->id);
        const auto captureInput = reampRoute != nullptr
                && reampRoute->enabled
                && reampRoute->type == TonePathType::hardware
            ? reampRoute->inputChannel
            : parent->inputChannel;
        target.versionTrack.inputChannel = captureInput;
        const auto legalName = juce::File::createLegalFileName(parent->name);
        target.file = folder.getNonexistentChildFile(
            "Recording-"
                + timestamp
                + "-"
                + juce::String(static_cast<int>(index + 1))
                + "-"
                + legalName,
            ".wav",
            false);
        requests.push_back({
            target.file,
            captureInput,
            parent->stereoInput ? 2 : 1
        });
        targets.push_back(std::move(target));
    }

    for (const auto& request : requests)
    {
        if (const auto enabled = ensureInputChannelsActive(
                request.firstInputChannel,
                request.channels);
            enabled.failed())
        {
            showError("Recording unavailable", enabled.getErrorMessage());
            return;
        }
    }

    activeRecordingPlan = project.recordingPlan(audioEngine.positionSeconds());
    recordingStartSeconds = activeRecordingPlan.captureStartSeconds;
    const auto result = audioEngine.startRecording(
        requests,
        activeRecordingPlan,
        !midiTrackIds.empty());
    if (result.failed())
    {
        showError("Recording unavailable", result.getErrorMessage());
        return;
    }

    activeRecordingTargets = std::move(targets);
    activeMidiRecordingTrackIds = std::move(midiTrackIds);
    std::vector<TimelineComponent::RecordingPreview> previews;
    previews.reserve(
        activeRecordingTargets.size()
        + activeMidiRecordingTrackIds.size());
    for (const auto& target : activeRecordingTargets)
        previews.push_back({ target.parentTrackId, recordingStartSeconds, 0.0, { 0.0f } });
    for (const auto& trackId : activeMidiRecordingTrackIds)
        previews.push_back({ trackId, recordingStartSeconds, 0.0, {} });
    timeline.setRecordingPreviews(std::move(previews));
    setStatus("Recording "
                  + juce::String(
                      static_cast<int>(
                          activeRecordingTargets.size()
                          + activeMidiRecordingTrackIds.size()))
                  + (activeRecordingTargets.size()
                             + activeMidiRecordingTrackIds.size()
                         == 1
                         ? " track."
                         : " synchronized tracks.")
                  + " Press REC or STOP to finish.",
              false,
              false);
}

void MainComponent::stopTransportAndRecording()
{
    playAfterRuntimeTransition = false;
    if (hasActiveRecordingTargets() || audioEngine.isRecording())
        finishRecording();
    else
    {
        audioEngine.stop();
        if (!audioEngine.resetPluginProcessing())
            setStatus("Stopped, but plugin pipelines could not be reset.", true);
    }

    recordButton.setIcon(StudioIcon::record);
    recordButton.setAccessibleLabel("Start recording");
    recordButton.setTooltip(
        "Record armed audio, MIDI, and instrument tracks");
    recordButton.setColour(juce::TextButton::buttonColourId,
                           juce::Colour(StudioColours::transportRaised));
    timeline.clearRecordingPreviews();
}

void MainComponent::finishRecording()
{
    if (recordingFinalizationInProgress)
        return;

    if (!hasActiveRecordingTargets() && !audioEngine.isRecording())
        return;

    midiEditor.drumPerformance().releaseAllNotes();
    auto pendingTargets = std::move(activeRecordingTargets);
    activeRecordingTargets.clear();
    auto pendingMidiTrackIds = std::move(activeMidiRecordingTrackIds);
    activeMidiRecordingTrackIds.clear();
    std::optional<StudioAudioEngine::MidiRecordingResult> midiRecording;
    if (!pendingMidiTrackIds.empty())
        midiRecording = audioEngine.stopMidiRecording();
    recordingFinalizationInProgress = true;
    recordButton.setIcon(StudioIcon::record);
    recordButton.setAccessibleLabel("Start recording");
    recordButton.setTooltip(
        "Record armed audio, MIDI, and instrument tracks");
    recordButton.setColour(juce::TextButton::buttonColourId,
                           juce::Colour(StudioColours::transportRaised));
    timeline.clearRecordingPreviews();
    setStatus(
        pendingTargets.empty()
            ? "Stopping MIDI capture..."
            : "Stopping capture and finalizing "
                + juce::String(static_cast<int>(pendingTargets.size()))
                + (pendingTargets.size() == 1
                       ? " WAV..."
                       : " synchronized WAVs..."),
        false,
        false);

    if (pendingTargets.empty())
    {
        auto recordings = audioEngine.stopRecording();
        completeRecording(
            {},
            std::move(recordings),
            std::move(pendingMidiTrackIds),
            std::move(midiRecording));
        return;
    }

    audioEngine.stopRecordingAsync(
        [safe = juce::Component::SafePointer<MainComponent>(this),
         targets = std::move(pendingTargets),
         midiTrackIds = std::move(pendingMidiTrackIds),
         capturedMidi = std::move(midiRecording)](auto recordings) mutable
        {
            if (safe != nullptr)
                safe->completeRecording(
                    std::move(targets),
                    std::move(recordings),
                    std::move(midiTrackIds),
                    std::move(capturedMidi));
        });
}

void MainComponent::completeRecording(
    std::vector<ActiveRecordingTarget> targets,
    std::vector<StudioAudioEngine::RecordingResult> recordings,
    std::vector<juce::String> midiTrackIds,
    std::optional<StudioAudioEngine::MidiRecordingResult> midiRecording)
{
    recordingFinalizationInProgress = false;
    if (targets.size() != recordings.size()
        || (recordings.empty() && midiTrackIds.empty()))
    {
        showError("Recording failed", "The recording engine returned an incomplete multitrack take.");
        return;
    }

    const auto expectedDuration = recordings.empty()
        ? midiRecording.has_value()
            ? midiRecording->durationSeconds
            : 0.0
        : recordings.front().durationSeconds;
    const auto durationTolerance = 1.0 / audioEngine.currentSampleRate();
    juce::String warning;
    std::vector<Track> completedTracks;
    juce::String firstClipId;
    for (std::size_t index = 0; index < targets.size(); ++index)
    {
        auto& target = targets[index];
        auto& recording = recordings[index];
        const auto* parent = project.findTrack(target.parentTrackId);
        if (recording.result.failed())
        {
            showError("Recording failed",
                      recording.result.getErrorMessage()
                          + " No take lanes were added; captured files remain in "
                          + target.file.getParentDirectory().getFullPathName());
            return;
        }
        if (parent == nullptr
            || recording.durationSeconds <= 0.0
            || !recording.file.existsAsFile()
            || recording.file.getSize() <= 44)
        {
            showError("Recording failed",
                      "A synchronized WAV is missing or empty. No take lanes were added; "
                      "captured files remain in "
                          + target.file.getParentDirectory().getFullPathName());
            return;
        }
        if (std::abs(recording.durationSeconds - expectedDuration) > durationTolerance)
        {
            showError("Recording failed",
                      "The captured WAV lengths do not match. No take lanes were added; "
                      "captured files remain in "
                          + target.file.getParentDirectory().getFullPathName());
            return;
        }

        const auto passes = recordingPasses(recording.durationSeconds,
                                            activeRecordingPlan);
        const auto* reampRoute = project.reampRouteForReturn(
            target.parentTrackId);
        const auto hardwareReturn = reampRoute != nullptr
            && reampRoute->enabled
            && reampRoute->type == TonePathType::hardware;
        const auto alignmentSeconds = hardwareReturn
            ? static_cast<double>(reampRoute->latencySamples
                                  + reampRoute->alignmentOffsetSamples)
                / audioEngine.currentSampleRate()
            : 0.0;
        for (std::size_t passIndex = 0; passIndex < passes.size(); ++passIndex)
        {
            auto take = target.versionTrack;
            if (passIndex > 0)
            {
                take.id = juce::Uuid().toString();
                take.versionNumber += static_cast<int>(passIndex);
                take.name = "v" + juce::String(take.versionNumber);
                take.clips.clear();
            }

            const auto& pass = passes[passIndex];
            AudioClip clip;
            clip.name = recording.file.getFileNameWithoutExtension()
                + (passes.size() > 1
                       ? " pass " + juce::String(static_cast<int>(passIndex + 1))
                       : juce::String());
            clip.sourceFile = recording.file;
            clip.sourceHash =
                juce::SHA256(recording.file).toHexString();
            clip.startSeconds = std::max(0.0,
                                         pass.timelineStartSeconds
                                             - alignmentSeconds);
            clip.sourceOffsetSeconds = pass.sourceOffsetSeconds;
            clip.durationSeconds = pass.durationSeconds;
            clip.sourceLengthSeconds = recording.durationSeconds;
            clip.sourceRangeStartSeconds = pass.sourceOffsetSeconds;
            clip.sourceRangeEndSeconds = pass.sourceOffsetSeconds
                + pass.durationSeconds;
            clip.polarityInverted = hardwareReturn
                && reampRoute->polarityInverted;
            clip.colour = take.colour;
            if (firstClipId.isEmpty())
                firstClipId = clip.id;
            take.clips.push_back(std::move(clip));
            completedTracks.push_back(std::move(take));
        }

        if (warning.isEmpty() && recording.warning.isNotEmpty())
            warning = recording.warning;
    }

    const auto completedTakeCount = completedTracks.size();
    std::vector<std::unique_ptr<ProjectCommand>> commands;
    juce::String selectionTrackId;
    if (!completedTracks.empty())
    {
        selectionTrackId = completedTracks.front().id;
        commands.push_back(std::make_unique<AddRecordingTakeCommand>(
            std::move(completedTracks)));
    }

    auto midiClipCount = 0;
    if (!midiTrackIds.empty())
    {
        if (!midiRecording.has_value()
            || midiRecording->result.failed())
        {
            const auto message = midiRecording.has_value()
                ? midiRecording->result.getErrorMessage()
                : juce::String("The MIDI capture result is unavailable.");
            if (commands.empty())
            {
                showError("MIDI recording failed", message);
                return;
            }
            warning << (warning.isNotEmpty() ? " " : "")
                    << message;
        }
        else
        {
            for (const auto& midiTrackId : midiTrackIds)
            {
                const auto* track = project.findTrack(midiTrackId);
                if (track == nullptr)
                {
                    warning << (warning.isNotEmpty() ? " " : "")
                            << "A recorded MIDI track was removed before capture completed.";
                    continue;
                }
                const DrumMap* drumMap = nullptr;
                const auto* performanceClip = track->id == selectedTrackId
                    ? project.findMidiClip(selectedClipId) : nullptr;
                const auto existingDrumClip = std::find_if(
                    track->midiClips.cbegin(),
                    track->midiClips.cend(),
                    [](const auto& clip)
                    {
                        return clip.editorMode == MidiEditorMode::drums
                            && clip.drumMapId.isNotEmpty();
                    });
                if (performanceClip != nullptr)
                    drumMap = project.findDrumMap(performanceClip->drumMapId);
                if (drumMap == nullptr && existingDrumClip != track->midiClips.cend())
                    drumMap = project.findDrumMap(
                        existingDrumClip->drumMapId);
                if (drumMap == nullptr
                    && track->name.containsIgnoreCase("drum")
                    && !project.drumMaps.empty())
                    drumMap = &project.drumMaps.front();
                const auto passes = recordingPasses(
                    midiRecording->durationSeconds,
                    activeRecordingPlan);
                for (std::size_t passIndex = 0;
                     passIndex < passes.size();
                     ++passIndex)
                {
                    const auto& pass = passes[passIndex];
                    const auto passStart = midiRecording->captureStartStreamSample
                        + static_cast<std::int64_t>(std::llround(
                            pass.sourceOffsetSeconds * midiRecording->sampleRate));
                    const auto passEnd = passStart + static_cast<std::int64_t>(
                        std::llround(pass.durationSeconds * midiRecording->sampleRate));
                    const auto targetKey = midiInputTrackKey(track->id);
                    if (std::none_of(
                            midiRecording->captured.events.cbegin(),
                            midiRecording->captured.events.cend(),
                            [passStart, passEnd, targetKey](const auto& event)
                            {
                                return (event.targetTrackKey == 0 || event.targetTrackKey == targetKey)
                                    && event.streamSample >= passStart && event.streamSample < passEnd
                                    && juce::MidiMessage(event.data.data(), event.size, 0.0).isNoteOn();
                            }))
                        continue;
                    juce::String conversionError;
                    auto converted = convertCapturedMidiToClip(
                        project,
                        midiRecording->captured,
                        passStart,
                        pass.timelineStartSeconds,
                        pass.durationSeconds,
                        midiRecording->sampleRate,
                        drumMap,
                        track->name
                            + " Recording"
                            + (passes.size() > 1
                                   ? " pass "
                                       + juce::String(
                                           static_cast<int>(
                                               passIndex + 1))
                                   : juce::String()),
                        conversionError,
                        track->id);
                    if (!converted.has_value())
                    {
                        warning << (warning.isNotEmpty() ? " " : "")
                                << track->name << ": "
                                << conversionError;
                        continue;
                    }
                    if (performanceClip != nullptr)
                        converted->clip.drumPadBindings = performanceClip->drumPadBindings;
                    if (selectionTrackId.isEmpty())
                    {
                        selectionTrackId = track->id;
                        firstClipId = converted->clip.id;
                    }
                    commands.push_back(
                        std::make_unique<AddMidiClipCommand>(
                            track->id,
                            std::move(converted->clip)));
                    ++midiClipCount;
                    if (converted->ignoredEvents > 0
                        || converted->unmatchedNoteOffs > 0)
                    {
                        warning << (warning.isNotEmpty() ? " " : "")
                                << "Ignored "
                                << juce::String(
                                       static_cast<juce::int64>(
                                           converted->ignoredEvents
                                           + converted->unmatchedNoteOffs))
                                << " unsupported or unmatched MIDI events.";
                    }
                }
            }
            if (midiRecording->warning.isNotEmpty())
            {
                warning << (warning.isNotEmpty() ? " " : "")
                        << midiRecording->warning;
            }
        }
    }

    if (commands.empty())
    {
        showError(
            "Recording failed",
            warning.isNotEmpty()
                ? warning
                : juce::String("The recording did not produce any clips."));
        return;
    }
    const auto commandName = completedTakeCount > 0 && midiClipCount > 0
        ? "Add audio and MIDI recording"
        : completedTakeCount > 0
            ? "Add recording take"
            : "Add MIDI recording";
    if (!perform(std::make_unique<BatchProjectCommand>(
            commandName,
            std::move(commands))))
        return;
    selectClip(selectionTrackId, firstClipId);
    auto savedMessage = juce::String("Saved ");
    if (completedTakeCount > 0)
    {
        savedMessage << juce::String(
                            static_cast<int>(completedTakeCount))
                     << (completedTakeCount == 1
                             ? " audio take"
                             : " synchronized audio takes");
    }
    if (midiClipCount > 0)
    {
        if (completedTakeCount > 0)
            savedMessage << " and ";
        savedMessage << juce::String(midiClipCount)
                     << (midiClipCount == 1
                             ? " editable MIDI clip"
                             : " editable MIDI clips");
    }
    savedMessage << " (" << juce::String(expectedDuration, 2) << " s).";
    setStatus(warning.isNotEmpty()
                  ? savedMessage + " " + warning
                  : savedMessage,
              warning.isNotEmpty());
}

void MainComponent::addAudioTrack()
{
    addTrack(TrackType::audio);
}

void MainComponent::addBusTrack()
{
    addTrack(TrackType::bus);
}

void MainComponent::addTrack(TrackType type)
{
    if (type == TrackType::controlRoom
        && std::any_of(
            project.tracks.cbegin(),
            project.tracks.cend(),
            [](const auto& track)
            {
                return track.type == TrackType::controlRoom;
            }))
    {
        setStatus("The project already has a control-room track.", true);
        return;
    }

    Track track;
    track.type = type;
    const auto trackCount = static_cast<int>(std::count_if(
        project.tracks.cbegin(),
        project.tracks.cend(),
        [type](const auto& candidate)
    {
        return candidate.type == type;
    }));
    const auto typeName = [&]
    {
        switch (type)
        {
            case TrackType::audio: return juce::String("Audio");
            case TrackType::instrument: return juce::String("Instrument");
            case TrackType::midi: return juce::String("MIDI");
            case TrackType::aux: return juce::String("Aux");
            case TrackType::bus: return juce::String("Bus");
            case TrackType::folder: return juce::String("Folder");
            case TrackType::vca: return juce::String("VCA");
            case TrackType::controlRoom: return juce::String("Control Room");
            case TrackType::master: return juce::String("Master");
        }
        return juce::String("Track");
    }();
    track.name = type == TrackType::controlRoom
        ? typeName
        : typeName + " " + juce::String(trackCount + 1);
    const std::array colours {
        juce::Colour(0xffdd5b3f),
        juce::Colour(0xffd99a42),
        juce::Colour(0xff78c6a3),
        juce::Colour(0xff7da9d9),
        juce::Colour(0xffb47ac4)
    };
    track.colour = colours[static_cast<std::size_t>(trackCount)
                           % colours.size()];
    const auto trackId = track.id;
    if (type == TrackType::controlRoom)
    {
        RoutingConnection monitorRoute;
        monitorRoute.name = "Master monitor";
        monitorRoute.kind = RouteKind::controlRoom;
        monitorRoute.sourceTrackId = project.masterTrackId();
        monitorRoute.destination.type = RouteEndpointType::track;
        monitorRoute.destination.trackId = trackId;
        std::vector<std::unique_ptr<ProjectCommand>> commands;
        commands.push_back(std::make_unique<AddTrackCommand>(track));
        commands.push_back(std::make_unique<AddRoutingConnectionCommand>(
            std::move(monitorRoute)));
        if (perform(std::make_unique<BatchProjectCommand>(
                "Add control room",
                std::move(commands))))
            selectTrack(trackId);
        return;
    }

    if (perform(std::make_unique<AddTrackCommand>(track)))
        selectTrack(trackId);
}

void MainComponent::showAddTrackMenu()
{
    juce::PopupMenu menu;
    const auto add = [this](TrackType type)
    {
        return [this, type] { addTrack(type); };
    };
    menu.addItem("Audio track", add(TrackType::audio));
    menu.addItem("Instrument track", add(TrackType::instrument));
    menu.addItem("Drum performance track", [this] { addDrumPerformanceTrack(); });
    menu.addItem("MIDI track", add(TrackType::midi));
    menu.addItem("Aux track", add(TrackType::aux));
    menu.addItem("Bus track", add(TrackType::bus));
    menu.addSeparator();
    menu.addItem("Folder track", add(TrackType::folder));
    menu.addItem("VCA track", add(TrackType::vca));
    menu.addSeparator();
    menu.addItem("Group selected tracks into folder", [this] { groupSelectedTracks(false); });
    menu.addItem("Group selected tracks into bus folder", [this] { groupSelectedTracks(true); });
    menu.addItem("Show all hidden tracks", [this] { showHiddenTracks(); });
    const auto hasControlRoom = std::any_of(
        project.tracks.cbegin(),
        project.tracks.cend(),
        [](const auto& track)
        {
            return track.type == TrackType::controlRoom;
        });
    menu.addItem("Control-room track",
                 !hasControlRoom,
                 false,
                 add(TrackType::controlRoom));
    menu.showMenuAsync(
        juce::PopupMenu::Options().withTargetComponent(addTrackButton));
}

void MainComponent::addDrumPerformanceTrack()
{
    if (hasActiveRecordingTargets() || recordingFinalizationInProgress)
    {
        setStatus("Stop and finalize the current take before adding a drum performance track.", true);
        return;
    }
    auto track = ProjectTemplates::createDrumPerformanceTrack(project, audioEngine.positionSeconds());
    const auto trackId = track.id;
    const auto clipId = track.midiClips.front().id;
    if (perform(std::make_unique<AddTrackCommand>(std::move(track))))
    {
        selectClip(trackId, clipId);
        midiEditor.showDrumPads();
        setStatus("Added a drum instrument and pads. Enable Keyboard to play; Record uses the song's count-in and click.");
    }
}

void MainComponent::duplicateSelectedTrack()
{
    if (hasActiveRecordingTargets() || recordingFinalizationInProgress)
    {
        setStatus("Stop and finalize recording before duplicating tracks.", true);
        return;
    }

    const auto* selected = project.findTrack(selectedTrackId);
    if (selected == nullptr || selected->type == TrackType::master)
    {
        setStatus("Select a non-master track to duplicate.", true);
        return;
    }

    auto command = std::make_unique<DuplicateTrackCommand>(selectedTrackId);
    auto* commandPointer = command.get();
    if (perform(std::move(command)))
        selectTrack(commandPointer->duplicatedTrackId());
}

void MainComponent::groupSelectedTracks(bool busFolder)
{
    if (hasActiveRecordingTargets() || recordingFinalizationInProgress || exportInProgress)
    {
        setStatus("Stop recording or rendering before grouping tracks.", true);
        return;
    }
    auto ids = timeline.selectedTrackIds();
    if (ids.empty() && selectedTrackId.isNotEmpty())
        ids.push_back(selectedTrackId);
    juce::String error;
    auto command = ArrangementEditing::groupTracks(project, ids, busFolder, error);
    if (command == nullptr)
    {
        setStatus(error, true);
        return;
    }
    const auto memberId = ids.front();
    if (perform(std::move(command)))
        if (const auto* member = project.findTrack(memberId))
            selectTrack(member->folderTrackId);
}

void MainComponent::changeTrackLifecycle(const juce::String& id,
                                        const std::function<void(TrackLifecycleState&)>& change)
{
    if (hasActiveRecordingTargets() || recordingFinalizationInProgress || exportInProgress)
    {
        setStatus("Stop recording or rendering before changing track availability.", true);
        return;
    }
    const auto* track = project.findTrack(id);
    if (track == nullptr)
        return;
    const auto before = TrackLifecycleState::fromTrack(*track);
    auto after = before;
    change(after);
    if (!after.active && before.active)
    {
        auto affected = ArrangementEditing::trackSubtreeIds(project, { id });
        std::erase_if(affected, [this](const auto& candidate) { return !project.isTrackActive(candidate); });
        juce::String error;
        if (!captureCurrentPluginStates(affected, error))
        {
            setStatus(error, true);
            return;
        }
    }
    perform(std::make_unique<SetTrackLifecycleCommand>(id, before, after, "Change track availability"));
}

void MainComponent::showHiddenTracks()
{
    std::vector<std::unique_ptr<ProjectCommand>> commands;
    for (const auto& track : project.tracks)
    {
        if (!track.hidden)
            continue;
        const auto before = TrackLifecycleState::fromTrack(track);
        auto after = before;
        after.hidden = false;
        commands.push_back(std::make_unique<SetTrackLifecycleCommand>(
            track.id, before, after, "Show track"));
    }
    if (!commands.empty())
        perform(std::make_unique<BatchProjectCommand>("Show hidden tracks", std::move(commands)));
}

juce::Result MainComponent::slipClip(const juce::String& id, double delta, bool allowClamp)
{
    if (hasActiveRecordingTargets() || audioEngine.isRecording() || recordingFinalizationInProgress || exportInProgress)
    {
        setStatus("Stop recording or rendering before slipping clips.", true);
        return juce::Result::fail(statusPanel.latestMessage());
    }
    const auto* clip = project.findClip(id);
    if (clip == nullptr)
    {
        setStatus("The audio clip to slip is unavailable.", true);
        return juce::Result::fail(statusPanel.latestMessage());
    }
    const auto linked = linkedClipsAt(id, clip->startSeconds + clip->durationSeconds * 0.5);
    auto minimum = -std::numeric_limits<double>::infinity();
    auto maximum = std::numeric_limits<double>::infinity();
    for (const auto& linkedId : linked.clipIds)
        if (const auto* member = project.findClip(linkedId))
        {
            minimum = std::max(minimum, member->sourceRangeStartSeconds - member->sourceOffsetSeconds);
            maximum = std::min(maximum, member->sourceRangeEnd() - member->sourceOffsetSeconds
                - member->sourceSpanSeconds());
        }
    if (minimum > maximum || !std::isfinite(delta)
        || (!allowClamp && (delta < minimum || delta > maximum)))
    {
        setStatus("The requested slip exceeds the common recoverable source range of the linked clips.", true);
        return juce::Result::fail(statusPanel.latestMessage());
    }
    delta = juce::jlimit(minimum, maximum, delta);
    const auto changed = updateLinkedClips(id, "Slip clip audio", [delta](auto& after, const auto& before, auto& error)
    {
        const auto slipped = ArrangementEditing::slipClip(before, delta, error);
        if (!slipped)
            return false;
        after = *slipped;
        return true;
    });
    return changed ? juce::Result::ok() : juce::Result::fail(statusPanel.latestMessage());
}

juce::Result MainComponent::stretchClip(const juce::String& id, double duration)
{
    if (hasActiveRecordingTargets() || audioEngine.isRecording() || recordingFinalizationInProgress || exportInProgress)
    {
        setStatus("Stop recording or rendering before stretching clips.", true);
        return juce::Result::fail(statusPanel.latestMessage());
    }
    const auto* clip = project.findClip(id);
    if (clip == nullptr)
    {
        setStatus("The audio clip to stretch is unavailable.", true);
        return juce::Result::fail(statusPanel.latestMessage());
    }
    const auto scale = duration / clip->durationSeconds;
    const auto changed = updateLinkedClips(id, "Stretch clip", [scale](auto& after, const auto& before, auto& error)
    {
        const auto stretched = ArrangementEditing::stretchClip(before, before.durationSeconds * scale, error);
        if (!stretched)
            return false;
        after = *stretched;
        return true;
    });
    return changed ? juce::Result::ok() : juce::Result::fail(statusPanel.latestMessage());
}

void MainComponent::deleteSelectedTrack()
{
    const auto* selected = project.findTrack(selectedTrackId);
    if (selected == nullptr || selected->type == TrackType::master)
    {
        setStatus("Select a non-master track to delete.", true);
        return;
    }
    if (hasActiveRecordingTargets() || recordingFinalizationInProgress)
    {
        setStatus("Stop and finalize recording before deleting tracks.", true);
        return;
    }

    const auto trackToDelete = selectedTrackId;
    const auto preferredSelection = selected->parentTrackId;
    if (!perform(std::make_unique<RemoveTrackCommand>(trackToDelete)))
        return;

    if (preferredSelection.isNotEmpty() && project.findTrack(preferredSelection) != nullptr)
    {
        selectTrack(preferredSelection);
        return;
    }

    const auto next = std::find_if(project.tracks.cbegin(), project.tracks.cend(), [](const auto& track)
    {
        return track.type != TrackType::master;
    });
    selectTrack(next != project.tracks.cend() ? next->id
                                              : project.tracks.back().id);
}

void MainComponent::showPluginPickerForTrack(
    const juce::String& trackId,
    juce::Rectangle<int> targetArea, const juce::String& containerId)
{
    selectTrack(trackId);
    auto browser =
        std::make_unique<PluginBrowserComponent>(
            pluginCatalog);
    auto* browserPointer = browser.get();
    browserPointer->setSize(440, 520);
    browserPointer->onPluginActivated =
        [safe = juce::Component::SafePointer<
             MainComponent>(this),
         trackId,
         containerId,
         browserPointer](
            const PluginCatalogEntry& entry)
    {
        if (safe != nullptr)
        {
            safe->selectTrack(trackId);
            safe->addPluginToSelectedTrack(entry, containerId);
        }
        if (auto* callout =
                browserPointer
                    ->findParentComponentOfClass<
                        juce::CallOutBox>();
            callout != nullptr)
        {
            callout->dismiss();
        }
    };
    browserPointer->onPluginValidate =
        [safe = juce::Component::SafePointer<
             MainComponent>(this)](
            const PluginCatalogEntry& entry)
    {
        if (safe != nullptr)
            safe->validatePlugin(entry);
    };
    juce::CallOutBox::launchAsynchronously(
        std::move(browser),
        targetArea,
        nullptr);
}

void MainComponent::addPluginToSelectedTrack(const PluginCatalogEntry& entry,
                                             const juce::String& containerId)
{
    const auto* selectedTrack = project.findTrack(selectedTrackId);
    const auto* track = selectedTrack != nullptr
            && selectedTrack->parentTrackId.isNotEmpty()
        ? project.findTrack(selectedTrack->parentTrackId)
        : selectedTrack;
    if (track == nullptr)
    {
        setStatus("Select a track before adding a plugin.", true);
        return;
    }
    if (entry.bundledDevice
        && entry.instrument
        && track->type != TrackType::instrument)
    {
        setStatus(
            entry.name
                + " requires an instrument track so its audio outputs can be routed.",
            true);
        return;
    }
    if (entry.bundledDevice
        && !entry.instrument
        && track->type == TrackType::midi)
    {
        setStatus(
            entry.name + " requires an audio-capable track.",
            true);
        return;
    }

    PluginInsert insert;
    insert.containerId = containerId;
    insert.pluginIdentifier = entry.identifier;
    insert.name = entry.name;
    insert.manufacturer = entry.manufacturer;
    insert.format = entry.format;
    insert.version = entry.version;
    insert.architecture = entry.architecture;
    insert.fileOrIdentifier = entry.fileOrIdentifier;
    insert.bundledDevice = entry.bundledDevice;
    insert.araCapable = entry.araCapable;
    insert.bridgeMode = defaultInsertBridgeMode();

    if (replacementInsertId.isNotEmpty())
    {
        const auto replacing = replacementInsertId;
        replacementInsertId.clear();
        if (perform(std::make_unique<ReplacePluginInsertCommand>(
                track->id,
                replacing,
                insert)))
        {
            setStatus(entry.name + " replaced the missing insert.");
            inspectorViewport.setViewPosition(
                0,
                juce::jmax(0, insertPanel->getY() - 16));
        }
        return;
    }

    if (perform(std::make_unique<AddPluginInsertCommand>(track->id, insert)))
    {
        setStatus(
            entry.name
            + (entry.bundledDevice
                   ? " added as a bundled insert."
                   : " added in-process. Double-click it to open its editor."));
        inspectorViewport.setViewPosition(
            0,
            juce::jmax(0, insertPanel->getY() - 16));
    }
}

void MainComponent::openPluginEditor(
    const juce::String& trackId,
    const juce::String& insertId)
{
    selectTrack(trackId);
    const auto* track = project.findTrack(trackId);
    const auto* insert = track != nullptr ? PluginRack::find(track->inserts, insertId) : nullptr;
    if (insert != nullptr && insert->isContainer())
    {
        setInspectorPanelVisible(true);
        inspectorRibbonTabs.setCurrentTabIndex(0);
        inspectorViewport.setViewPosition(0, juce::jmax(0, insertPanel->getY() - 16));
        setStatus("Edit " + insert->name + " in the insert rack tree.");
        return;
    }
    if (const auto result = audioEngine.showPluginEditor(insertId);
        result.failed())
    {
        setStatus(result.getErrorMessage(), true);
    }
    else
    {
        setStatus("Plugin editor opened.");
    }
}

void MainComponent::validatePlugin(const PluginCatalogEntry& entry)
{
    if (entry.bundledDevice)
    {
        setStatus("Bundled devices are covered by the Studio Duo DSP tests.");
        return;
    }
    setStatus("Validating " + entry.name + " in a separate process...");
    const juce::Component::SafePointer<MainComponent> safe(this);
    compatibilityValidator.addJob([safe, entry]
    {
        juce::ChildProcess process;
        const auto executable = backgroundWorkerExecutable(
            juce::File::getSpecialLocation(juce::File::currentExecutableFile));
        juce::StringArray arguments;
        arguments.add(executable.getFullPathName());
        arguments.add("--validate-plugin");
        arguments.add(entry.identifier);
        auto output = juce::String();
        auto result = 1;
        if (!executable.existsAsFile())
        {
            output = "The compatibility worker is missing. Reinstall Studio Duo: " + executable.getFullPathName();
        }
        else if (!process.start(arguments))
        {
            output = "Could not launch the compatibility validator.";
        }
        else if (!process.waitForProcessToFinish(60000))
        {
            process.kill();
            output = "Compatibility validation timed out.";
        }
        else
        {
            output = process.readAllProcessOutput();
            result = static_cast<int>(process.getExitCode());
        }
        juce::MessageManager::callAsync(
            [safe, entry, output, result]
            {
                if (safe == nullptr)
                    return;
                safe->pluginCatalog.recordValidation(
                    entry,
                    result == 0 ? "pass" : "fail");
                safe->setStatus(
                    result == 0
                        ? entry.name + " passed compatibility validation."
                        : entry.name + " failed compatibility validation.",
                    result != 0);
                juce::AlertWindow::showMessageBoxAsync(
                    result == 0
                        ? juce::MessageBoxIconType::InfoIcon
                        : juce::MessageBoxIconType::WarningIcon,
                    entry.name + " compatibility",
                    output.substring(0, 8000));
            });
    });
}

void MainComponent::checkInstalledVstPlugins()
{
    auto folders =
        pluginCatalog.defaultVst3SearchFolders();
    folders.addArray(
        pluginCatalog.customVst3SearchFolders());
#if JUCE_MAC
    folders.add("/Library/Audio/Plug-Ins/VST3");
    folders.add(
        juce::File::getSpecialLocation(
            juce::File::userHomeDirectory)
            .getChildFile("Library/Audio/Plug-Ins/VST3")
            .getFullPathName());
#elif JUCE_WINDOWS
    const auto programFiles =
        juce::File::getSpecialLocation(
            juce::File::globalApplicationsDirectory);
    folders.add(
        programFiles
            .getChildFile("Common Files/VST3")
            .getFullPathName());
    const auto localAppData =
        juce::File::getSpecialLocation(
            juce::File::userApplicationDataDirectory);
    folders.add(
        localAppData
            .getChildFile("Programs/Common/VST3")
            .getFullPathName());
#endif
    folders =
        PluginSearchPaths::normalizeAndDeduplicate(
            folders,
            PluginSearchPaths::nativePathStyle());
    setStatus(
        "Checking default and configured VST3 folders...",
        false,
        false);
    const juce::Component::SafePointer<MainComponent> safe(this);
    compatibilityValidator.addJob(
        [safe, folders]
    {
        juce::StringArray found;
        juce::StringArray readableFolders;
        juce::StringArray unavailableFolders;
        for (const auto& path : folders)
        {
            const juce::File folder(path);
            if (!folder.isDirectory()
                || !folder.hasReadAccess())
            {
                unavailableFolders.add(path);
                continue;
            }
            readableFolders.add(path);
            juce::Array<juce::File> candidates;
            folder.findChildFiles(
                candidates,
                juce::File::findFilesAndDirectories,
                true,
                "*.vst3");
            for (const auto& candidate : candidates)
                found.addIfNotAlreadyThere(
                    candidate.getFullPathName());
        }
        found.sort(true);
        juce::MessageManager::callAsync(
            [safe,
             found,
             readableFolders,
             unavailableFolders]
            {
                if (safe == nullptr)
                    return;
                auto details =
                    juce::String("Checked folders:\n");
                for (const auto& folder : readableFolders)
                    details << "• " << folder << "\n";
                if (!unavailableFolders.isEmpty())
                {
                    details
                        << "\nUnavailable default/configured folders:\n";
                    for (const auto& folder : unavailableFolders)
                        details << "• " << folder << "\n";
                }
                if (!found.isEmpty())
                {
                    details << "\nVST3 plug-ins found:\n";
                    for (const auto& plugin : found)
                        details << "• " << plugin << "\n";
                }
                safe->setStatus(
                    found.isEmpty()
                        ? "No installed VST3 plug-ins found in default or configured folders."
                        : "Found "
                            + juce::String(found.size())
                            + " installed VST3 plug-in"
                            + (found.size() == 1 ? "." : "s."),
                    false);
                juce::AlertWindow::showMessageBoxAsync(
                    juce::MessageBoxIconType::InfoIcon,
                    "Installed VST3 plug-ins",
                    details.substring(0, 12000));
            });
    });
}

void MainComponent::changePluginMode(const juce::String& trackId,
                                     const juce::String& insertId,
                                     PluginBridgeMode mode)
{
    const auto* track = project.findTrack(trackId);
    const auto* insert = track != nullptr ? PluginRack::find(track->inserts, insertId) : nullptr;
    if (insert == nullptr)
    {
        setStatus("The plugin is no longer available. Select an existing insert.", true);
        return;
    }
    if (insert->bridgeMode == mode)
        return;
    if (!requiresReducedIsolationConsent(*insert, mode))
    {
        perform(std::make_unique<SetPluginBridgeModeCommand>(
            trackId,
            insertId,
            mode));
        return;
    }

    if (!projectPackage.exists())
    {
        showError(
            "Save required",
            "Save the project before enabling reduced-isolation plugin hosting so Studio Duo can create a recovery point.");
        return;
    }

    const auto ara = mode == PluginBridgeMode::araCompatibility;
    const auto projectId = project.id;
    const auto package = projectPackage;
    const auto identifier = insert->pluginIdentifier;
    auto* dialog = new juce::AlertWindow(
        ara ? "Enable ARA 2 compatibility mode?" : "Enable trusted in-process mode?",
        reducedIsolationWarning(mode),
        juce::MessageBoxIconType::WarningIcon);
    dialog->addButton(
        ara ? "Enable ARA 2" : "Enable trusted mode",
        1,
        juce::KeyPress(juce::KeyPress::returnKey));
    dialog->addButton(
        "Cancel",
        0,
        juce::KeyPress(juce::KeyPress::escapeKey));
    dialog->centreAroundComponent(insertPanel.get(), 540, 260);
    const juce::Component::SafePointer<MainComponent> safe(this);
    dialog->enterModalState(
        true,
        juce::ModalCallbackFunction::create(
            [safe, trackId, insertId, mode, projectId, package, identifier](int result)
            {
                if (safe == nullptr || result != 1)
                    return;
                const auto* currentTrack = safe->project.findTrack(trackId);
                const auto* currentInsert = currentTrack != nullptr
                    ? PluginRack::find(currentTrack->inserts, insertId) : nullptr;
                if (safe->project.id != projectId || safe->projectPackage != package
                    || currentInsert == nullptr || currentInsert->pluginIdentifier != identifier)
                {
                    safe->setStatus("The project or plugin changed. Request the hosting mode again.", true);
                    return;
                }
                std::vector<juce::String> trackIds;
                for (const auto& current : safe->project.tracks)
                    trackIds.push_back(current.id);
                juce::String stateError;
                if (!safe->captureCurrentPluginStates(trackIds, stateError))
                {
                    safe->showError("Plugin recovery state failed", stateError);
                    return;
                }
                if (safe->project.id != projectId || safe->projectPackage != package)
                {
                    safe->setStatus("The project changed while capturing recovery state. Request the hosting mode again.", true);
                    return;
                }
                if (const auto recovery = ProjectFile::writeRecoveryPoint(safe->project, package);
                    recovery.failed())
                {
                    safe->showError("Plugin recovery point failed", recovery.getErrorMessage());
                    return;
                }
                safe->perform(std::make_unique<SetPluginBridgeModeCommand>(
                    trackId,
                    insertId,
                    mode));
            }),
        true);
}

juce::Result MainComponent::changeDrumSoundPreset(
    const juce::String& trackId, int presetIndex)
{
    const auto& names = DrumDeviceProcessor::soundPresetNames();
    if (!juce::isPositiveAndBelow(presetIndex, names.size()))
        return juce::Result::fail("Choose a valid drum kit sound preset.");
    const auto* track = project.findTrack(trackId);
    const auto preset = findDrumPresetTarget(track, audioEngine.pluginRuntimeStatuses());
    if (!preset.has_value())
        return juce::Result::fail(
            "An active Metal Drum Composer must be ready on this track before changing its kit sound.");
    const auto normalized = static_cast<float>(presetIndex)
        / static_cast<float>(names.size() - 1);
    juce::String error;
    if (!audioEngine.setPluginParameter(
            preset->insertId, preset->parameter.index, normalized, error))
        return juce::Result::fail(error);

    AutomationTarget target;
    target.type = AutomationTargetType::deviceParameter;
    target.trackId = trackId;
    target.insertId = preset->insertId;
    target.parameterId = preset->parameter.id;
    target.parameterIndex = preset->parameter.index;
    const auto preview = track->automationArmed
        && track->automationMode == AutomationMode::preview;
    const auto laneName = "Metal Drum Composer / Kit sound preset";
    beginAutomationGesture(target, laneName, preset->parameter.value);
    endAutomationGesture(target, laneName, normalized);
    if (!preview)
    {
        dirty = true;
        projectLabel.setProjectName(project.name, dirty);
        setStatus("Drum kit sound: " + names[presetIndex] + ".");
    }
    return juce::Result::ok();
}

void MainComponent::showDrumKitTuning(const juce::String& trackId, int note)
{
    const auto statuses = audioEngine.pluginRuntimeStatuses();
    const auto* status = findDrumRuntime(project.findTrack(trackId), statuses);
    if (status == nullptr)
    {
        setStatus("An active Metal Drum Composer must be ready before tuning its kit.", true);
        return;
    }
    const auto insertId = status->insertId;
    const auto drum = DrumDeviceProcessor::tunableDrumForNote(note);
    auto panel = std::make_unique<DrumKitTuningComponent>(status->parameters, drum >= 0 ? drum : 0);
    const juce::Component::SafePointer<MainComponent> safe(this);
    const auto targetFor = [trackId, insertId](const PluginParameterDescriptor& parameter)
    {
        AutomationTarget target;
        target.type = AutomationTargetType::deviceParameter;
        target.trackId = trackId;
        target.insertId = insertId;
        target.parameterId = parameter.id;
        target.parameterIndex = parameter.index;
        return target;
    };
    panel->onRefreshParameters = [safe, trackId, insertId]
    {
        if (safe == nullptr)
            return std::vector<PluginParameterDescriptor> {};
        const auto current = safe->audioEngine.pluginRuntimeStatuses();
        const auto* runtime = findDrumRuntime(safe->project.findTrack(trackId), current, insertId);
        return runtime != nullptr ? runtime->parameters : std::vector<PluginParameterDescriptor> {};
    };
    panel->onValueChanged = [safe, trackId, insertId](const PluginParameterDescriptor& parameter, float value)
    {
        if (safe == nullptr)
            return juce::Result::fail("The project window is no longer available.");
        const auto current = safe->audioEngine.pluginRuntimeStatuses();
        const auto* track = safe->project.findTrack(trackId);
        const auto* runtime = findDrumRuntime(track, current, insertId);
        if (runtime == nullptr
            || std::none_of(runtime->parameters.cbegin(), runtime->parameters.cend(),
                [&parameter](const auto& candidate)
                { return candidate.id == parameter.id && candidate.index == parameter.index; }))
            return juce::Result::fail("The drum instrument's tuning control is unavailable.");
        if (!std::isfinite(value) || value < 0.0f || value > 1.0f)
            return juce::Result::fail("The drum tuning value is out of range.");
        juce::String error;
        if (!safe->audioEngine.setPluginParameter(insertId, parameter.index, value, error))
            return juce::Result::fail(error);
        if (!(track->automationArmed && track->automationMode == AutomationMode::preview))
        {
            safe->dirty = true;
            safe->projectLabel.setProjectName(safe->project.name, safe->dirty);
        }
        return juce::Result::ok();
    };
    panel->onResetRequested = [safe, trackId, insertId, targetFor](
        const std::vector<DrumKitTuningComponent::ResetValue>& changes)
        -> std::optional<juce::Result>
    {
        if (safe == nullptr)
            return juce::Result::fail("The project window is no longer available.");
        const auto* track = safe->project.findTrack(trackId);
        if (track == nullptr)
            return juce::Result::fail("The drum instrument's tuning control is unavailable.");
        if (!(track->automationArmed && track->automationMode == AutomationMode::preview))
            return std::nullopt;
        const auto current = safe->audioEngine.pluginRuntimeStatuses();
        const auto* runtime = findDrumRuntime(track, current, insertId);
        if (runtime == nullptr)
            return juce::Result::fail("The drum instrument's tuning control is unavailable.");
        std::vector<AutomationPreviewTarget> targets;
        const auto seconds = safe->audioEngine.positionSeconds();
        for (const auto& change : changes)
        {
            const auto parameter = std::find_if(
                runtime->parameters.cbegin(), runtime->parameters.cend(),
                [&change](const auto& candidate)
                {
                    return candidate.id == change.parameter.id
                        && candidate.index == change.parameter.index && candidate.automatable
                        && std::isfinite(candidate.value)
                        && candidate.value >= 0.0f && candidate.value <= 1.0f;
                });
            if (parameter == runtime->parameters.cend())
                return juce::Result::fail("The drum instrument's tuning control is unavailable.");
            if (!std::isfinite(change.value) || change.value < 0.0f || change.value > 1.0f)
                return juce::Result::fail("The drum tuning value is out of range.");
            targets.push_back({ targetFor(*parameter), "Metal Drum Composer / " + parameter->name,
                                seconds, seconds, parameter->value, change.value });
        }
        const auto result = safe->pendingAutomationPreview.stageReset(std::move(targets));
        if (result.wasOk() && !safe->pendingAutomationPreview.empty())
            safe->setStatus("Automation preview ready to commit.");
        return result;
    };
    panel->onGestureStarted = [safe, targetFor](const auto& parameter, float value)
    {
        if (safe != nullptr)
            safe->beginAutomationGesture(targetFor(parameter), "Metal Drum Composer / " + parameter.name, value);
    };
    panel->onGestureEnded = [safe, targetFor](const auto& parameter, float value)
    {
        if (safe != nullptr)
            safe->endAutomationGesture(targetFor(parameter), "Metal Drum Composer / " + parameter.name, value);
    };
    panel->onGestureCancelled = [safe, targetFor](const auto& parameter)
    {
        if (safe != nullptr && safe->activeAutomationGesture.has_value()
            && sameAutomationTarget(safe->activeAutomationGesture->target, targetFor(parameter)))
            safe->activeAutomationGesture.reset();
    };
    panel->onAudition = [safe, trackId, insertId](int drumNote)
    {
        if (safe == nullptr || safe->currentAudioDevice() == nullptr)
            return juce::Result::fail("Enable an audio output in Settings > Audio / MIDI to tap the drum.");
        const auto current = safe->audioEngine.pluginRuntimeStatuses();
        if (findDrumRuntime(safe->project.findTrack(trackId), current, insertId) == nullptr)
            return juce::Result::fail("The drum instrument is no longer available for audition.");
        if (const auto result = safe->audioEngine.enqueueMidiInput(
                trackId, juce::MidiMessage::noteOn(1, drumNote, juce::uint8(110))); result.failed())
            return result;
        return safe->audioEngine.enqueueMidiInput(trackId, juce::MidiMessage::noteOff(1, drumNote));
    };
    panel->onStatus = [safe](const auto& message, bool error)
    {
        if (safe != nullptr)
            safe->setStatus(message, error);
    };
    juce::CallOutBox::launchAsynchronously(
        std::move(panel), midiEditor.drumPerformance().getScreenBounds(), nullptr);
}

void MainComponent::showPluginParameters(const juce::String& trackId,
                                         const juce::String& insertId)
{
    const auto statuses = audioEngine.pluginRuntimeStatuses();
    const auto status = std::find_if(
        statuses.cbegin(),
        statuses.cend(),
        [&insertId](const auto& candidate)
        {
            return candidate.insertId == insertId;
        });
    if (status == statuses.cend()
        || status->state
            != StudioAudioEngine::PluginRuntimeStatus::State::ready)
    {
        setStatus("The processor must be ready before editing parameters.", true);
        return;
    }
    if (status->parameters.empty())
    {
        setStatus("This processor exposes no editable parameters.", true);
        return;
    }

    auto panel = std::make_unique<PluginParameterPanel>(
        status->name,
        insertId,
        status->parameters);
    const juce::Component::SafePointer<MainComponent> safe(this);
    const auto* projectTrack = project.findTrack(trackId);
    const auto projectInsert = projectTrack != nullptr
        ? std::find_if(
              projectTrack->inserts.cbegin(),
              projectTrack->inserts.cend(),
              [&insertId](const auto& candidate)
              {
                  return candidate.id == insertId;
              })
        : std::vector<PluginInsert>::const_iterator {};
    const auto bundledDevice =
        projectTrack != nullptr
        && projectInsert != projectTrack->inserts.cend()
        && projectInsert->bundledDevice;
    const auto targetFor = [
        trackId,
        bundledDevice](
        const juce::String& changedInsertId,
        const juce::String& parameterId,
        int parameterIndex)
    {
        AutomationTarget target;
        target.type = bundledDevice
            ? AutomationTargetType::deviceParameter
            : AutomationTargetType::pluginParameter;
        target.trackId = trackId;
        target.insertId = changedInsertId;
        target.parameterId = parameterId;
        target.parameterIndex = parameterIndex;
        return target;
    };
    panel->onValueChanged = [safe](
                                const auto& changedInsertId,
                                const auto&,
                                const auto&,
                                int parameterIndex,
                                float value)
    {
        if (safe == nullptr)
            return;
        juce::String error;
        if (!safe->audioEngine.setPluginParameter(
                changedInsertId,
                parameterIndex,
                value,
                error))
            safe->setStatus(error, true);
    };
    panel->onGestureStarted = [
        safe,
        targetFor,
        processorName = status->name](
        const auto& changedInsertId,
        const auto& parameterId,
        const auto& parameterName,
        int parameterIndex,
        float value)
    {
        if (safe == nullptr)
            return;
        safe->beginAutomationGesture(
            targetFor(
                changedInsertId,
                parameterId,
                parameterIndex),
            processorName + " / " + parameterName,
            value);
    };
    panel->onGestureEnded = [
        safe,
        targetFor,
        processorName = status->name](
        const auto& changedInsertId,
        const auto& parameterId,
        const auto& parameterName,
        int parameterIndex,
        float value)
    {
        if (safe == nullptr)
            return;
        const auto target = targetFor(
            changedInsertId,
            parameterId,
            parameterIndex);
        safe->endAutomationGesture(
            target,
            processorName + " / " + parameterName,
            value);
    };
    juce::CallOutBox::launchAsynchronously(
        std::move(panel),
        insertPanel->getScreenBounds(),
        nullptr);
    selectTrack(trackId);
}

void MainComponent::splitSelectedClip()
{
    if (selectedClipId.isEmpty())
    {
        setStatus("Select a clip before splitting.", true);
        return;
    }

    const auto playheadSeconds = audioEngine.positionSeconds();
    const auto linked = linkedClipsAt(selectedClipId,
                                      playheadSeconds);
    if (!linked.isComplete())
    {
        setStatus("Every linked track needs an active clip at the split position.", true);
        return;
    }

    std::vector<std::unique_ptr<ProjectCommand>> commands;
    for (const auto& clipId : linked.clipIds)
        commands.push_back(std::make_unique<SplitClipCommand>(
            clipId,
            playheadSeconds));
    perform(std::make_unique<BatchProjectCommand>(
        linked.isLinked() ? "Split linked clips" : "Split clip",
        std::move(commands)));
}

void MainComponent::trimSelectedClipStartToPlayhead()
{
    const auto* clip = project.findClip(selectedClipId);
    if (clip == nullptr)
    {
        setStatus("Select a clip before trimming.", true);
        return;
    }

    const auto playheadSeconds = audioEngine.positionSeconds();
    if (playheadSeconds <= clip->startSeconds + 0.001
        || playheadSeconds >= clip->endSeconds() - 0.001)
    {
        setStatus("Place the playhead inside the selected clip before trimming its start.", true);
        return;
    }

    const auto removedDuration = playheadSeconds - clip->startSeconds;
    trimClip(clip->id,
             playheadSeconds,
             clip->sourceOffsetSeconds + removedDuration,
             clip->durationSeconds - removedDuration);
}

void MainComponent::trimSelectedClipEndToPlayhead()
{
    const auto* clip = project.findClip(selectedClipId);
    if (clip == nullptr)
    {
        setStatus("Select a clip before trimming.", true);
        return;
    }

    const auto playheadSeconds = audioEngine.positionSeconds();
    if (playheadSeconds <= clip->startSeconds + 0.001
        || playheadSeconds >= clip->endSeconds() - 0.001)
    {
        setStatus("Place the playhead inside the selected clip before trimming its end.", true);
        return;
    }

    trimClip(clip->id,
             clip->startSeconds,
             clip->sourceOffsetSeconds,
             playheadSeconds - clip->startSeconds);
}

void MainComponent::copySelectedClip()
{
    if (project.findClip(selectedClipId) == nullptr
        && project.findMidiClip(selectedClipId) == nullptr)
    {
        setStatus("Select a clip before copying.", true);
        return;
    }

    copiedClipId = selectedClipId;
    setStatus("Clip copied. Press Command/Ctrl+V to duplicate it.");
}

void MainComponent::pasteCopiedClip()
{
    if (copiedClipId.isEmpty())
    {
        setStatus("Copy a clip before pasting.", true);
        return;
    }

    duplicateClip(copiedClipId);
}

void MainComponent::duplicateSelectedClip()
{
    if (selectedClipId.isEmpty())
    {
        setStatus("Select a clip before duplicating.", true);
        return;
    }

    duplicateClip(selectedClipId);
}

void MainComponent::duplicateClip(const juce::String& clipId)
{
    if (const auto* source = project.findMidiClip(clipId))
    {
        const auto* track = project.findTrackContainingMidiClip(clipId);
        if (track == nullptr)
        {
            setStatus("The MIDI clip to duplicate is unavailable.", true);
            return;
        }
        auto duplicate = *source;
        regenerateMidiClipIds(duplicate);
        duplicate.name += " Copy";
        duplicate.startBeats = source->endBeats();
        const auto duplicatedId = duplicate.id;
        if (perform(std::make_unique<AddMidiClipCommand>(
                track->id,
                std::move(duplicate))))
        {
            selectClip(track->id, duplicatedId);
            setStatus("MIDI clip duplicated and opened in the lower editor.");
        }
        return;
    }

    auto command = std::make_unique<DuplicateClipCommand>(clipId);
    auto* commandPointer = command.get();
    if (!perform(std::move(command)))
        return;

    selectClip(commandPointer->duplicatedTrackId(),
               commandPointer->duplicatedClipId());
    setStatus("Clip duplicated and selected. Drag it to reposition.");
}

void MainComponent::deleteSelectedClip()
{
    if (selectedClipId.isEmpty())
        return;

    if (project.findMidiClip(selectedClipId) != nullptr)
    {
        if (perform(std::make_unique<DeleteMidiClipCommand>(
                selectedClipId)))
        {
            selectedClipId.clear();
            timeline.setSelection(selectedTrackId, {});
            midiEditor.setSelection(selectedTrackId, {});
            updateInspector();
            resized();
        }
        return;
    }

    const auto* selected = project.findClip(selectedClipId);
    const auto reference = selected != nullptr
        ? selected->startSeconds + selected->durationSeconds * 0.5
        : audioEngine.positionSeconds();
    const auto linked = linkedClipsAt(selectedClipId, reference);
    if (!linked.isComplete())
    {
        setStatus("Every linked track needs an active clip for a phase-locked delete.", true);
        return;
    }
    std::vector<std::unique_ptr<ProjectCommand>> commands;
    for (const auto& clipId : linked.clipIds)
        commands.push_back(std::make_unique<DeleteClipCommand>(clipId));
    if (perform(std::make_unique<BatchProjectCommand>(
            linked.isLinked() ? "Delete linked clips" : "Delete clip",
            std::move(commands))))
    {
        selectedClipId.clear();
        timeline.setSelection(selectedTrackId, {});
        updateInspector();
    }
}

void MainComponent::createMidiClip(const juce::String& trackId,
                                   double startSeconds)
{
    const auto* track = project.findTrack(trackId);
    if (track == nullptr
        || track->parentTrackId.isNotEmpty()
        || (track->type != TrackType::midi
            && track->type != TrackType::instrument))
    {
        setStatus(
            "Select a root MIDI or instrument track before creating a MIDI clip.",
            true);
        return;
    }

    const auto meter = project.meterAt(startSeconds);
    MidiClip clip;
    clip.name = track->name + " MIDI";
    clip.startBeats = project.beatsAt(std::max(0.0, startSeconds));
    clip.durationBeats = static_cast<double>(meter.numerator)
        * 4.0
        / static_cast<double>(meter.denominator);
    const auto clipId = clip.id;
    if (perform(std::make_unique<AddMidiClipCommand>(
            track->id,
            std::move(clip))))
    {
        selectClip(track->id, clipId);
        midiEditor.grabKeyboardFocus();
        setStatus("Created an editable MIDI clip. Double-click empty MIDI track space to create another.");
    }
}

void MainComponent::editMidiClip(const juce::String& trackId,
                                 const MidiClip& before,
                                 const MidiClip& after,
                                 const juce::String& commandName)
{
    if (perform(std::make_unique<SetMidiClipStateCommand>(
            trackId,
            before,
            after,
            commandName)))
    {
        selectedTrackId = trackId;
        selectedClipId = after.id;
        timeline.setSelection(trackId, after.id);
        midiEditor.setSelection(trackId, after.id);
    }
}

void MainComponent::captureRetrospectiveMidi()
{
    const auto* track = project.findTrack(selectedTrackId);
    if (track == nullptr
        || track->parentTrackId.isNotEmpty()
        || (track->type != TrackType::midi
            && track->type != TrackType::instrument))
    {
        setStatus(
            "Select a MIDI or instrument track before retrospective capture.",
            true);
        return;
    }

    auto capture = audioEngine.captureRetrospectiveMidi(30.0, track->id);
    if (capture.result.failed())
    {
        setStatus(capture.result.getErrorMessage(), true);
        return;
    }
    const DrumMap* map = nullptr;
    if (const auto* selected = project.findMidiClip(selectedClipId))
        map = project.findDrumMap(selected->drumMapId);
    if (map == nullptr && track->name.containsIgnoreCase("drum")
        && !project.drumMaps.empty())
        map = &project.drumMaps.front();

    juce::String error;
    auto converted = convertCapturedMidiToClip(
        project,
        capture.captured,
        capture.captureStartStreamSample,
        capture.timelineStartSeconds,
        capture.durationSeconds,
        capture.sampleRate,
        map,
        "Retrospective MIDI",
        error,
        track->id);
    if (!converted.has_value())
    {
        setStatus(error, true);
        return;
    }
    if (const auto* selected = project.findMidiClip(selectedClipId))
        converted->clip.drumPadBindings = selected->drumPadBindings;
    const auto clipId = converted->clip.id;
    if (perform(std::make_unique<AddMidiClipCommand>(
            track->id,
            std::move(converted->clip))))
    {
        selectClip(track->id, clipId);
        auto message = juce::String("Captured recent MIDI as an editable clip.");
        if (capture.warning.isNotEmpty())
            message << " " << capture.warning;
        if (converted->ignoredEvents > 0
            || converted->unmatchedNoteOffs > 0)
        {
            message << " Ignored "
                    << juce::String(
                           static_cast<juce::int64>(
                               converted->ignoredEvents
                               + converted->unmatchedNoteOffs))
                    << " unsupported or unmatched events.";
        }
        setStatus(message, capture.warning.isNotEmpty());
    }
}

void MainComponent::importDrumMap()
{
    fileChooser = std::make_unique<juce::FileChooser>(
        "Import Studio Duo drum map",
        juce::File::getSpecialLocation(
            juce::File::userDocumentsDirectory),
        "*.json",
        true,
        false);
    fileChooser->launchAsync(
        juce::FileBrowserComponent::openMode
            | juce::FileBrowserComponent::canSelectFiles,
        [safe = juce::Component::SafePointer<MainComponent>(this)](
            const juce::FileChooser& chooser)
        {
            if (safe == nullptr)
                return;
            const auto file = chooser.getResult();
            if (!file.existsAsFile())
                return;
            const auto parsed = juce::JSON::parse(
                file.loadFileAsString());
            juce::String error;
            auto map = DrumMap::fromVar(parsed, error);
            if (!map.has_value())
            {
                safe->showError("Drum map import failed", error);
                return;
            }
            map->source = file.getFullPathName();
            auto before = ProjectMidiResources::fromProject(
                safe->project);
            auto after = before;
            const auto existing = std::find_if(
                after.drumMaps.begin(),
                after.drumMaps.end(),
                [&map](const auto& candidate)
                {
                    return candidate.id == map->id;
                });
            if (existing != after.drumMaps.end())
                *existing = *map;
            else
                after.drumMaps.push_back(*map);

            std::vector<std::unique_ptr<ProjectCommand>> commands;
            commands.push_back(
                std::make_unique<SetProjectMidiResourcesCommand>(
                    before,
                    after,
                    "Import drum map"));
            if (const auto* clip =
                    safe->project.findMidiClip(safe->selectedClipId))
            {
                auto edited = *clip;
                edited.editorMode = MidiEditorMode::drums;
                edited.drumMapId = map->id;
                for (auto& note : edited.notes)
                    applyDrumMapMetadata(note, &*map);
                commands.push_back(
                    std::make_unique<SetMidiClipStateCommand>(
                        safe->selectedTrackId,
                        *clip,
                        std::move(edited),
                        "Assign imported drum map"));
            }
            if (safe->perform(std::make_unique<BatchProjectCommand>(
                    "Import drum map",
                    std::move(commands))))
                safe->setStatus("Imported drum map " + map->name + ".");
        });
}

void MainComponent::editDrumMapEntry(int pitch)
{
    const auto* clip = project.findMidiClip(selectedClipId);
    const auto* map = clip != nullptr
        ? project.findDrumMap(clip->drumMapId)
        : nullptr;
    if (map == nullptr)
    {
        setStatus("Select a drum MIDI clip with a drum map first.", true);
        return;
    }
    const auto* entry = map->entryForPitch(pitch);
    if (entry == nullptr)
    {
        setStatus("Select a named drum-map row before editing.", true);
        return;
    }

    auto* dialog = new juce::AlertWindow(
        "Edit drum-map entry",
        "Edit the selected kit piece while preserving its stable ID.",
        juce::MessageBoxIconType::NoIcon);
    dialog->addTextEditor("name", entry->name, "Kit piece");
    dialog->addTextEditor(
        "articulation",
        entry->articulation,
        "Articulation");
    dialog->addTextEditor(
        "choke",
        entry->chokeGroup,
        "Choke group");
    dialog->addTextEditor(
        "cymbal",
        cymbalStateToString(entry->cymbalState),
        "Cymbal state");
    dialog->addTextEditor(
        "foot",
        juce::String(entry->footControlCC),
        "Foot-control CC (-1 disables)");
    juce::StringArray roundRobin;
    for (const auto note : entry->roundRobinNotes)
        roundRobin.add(juce::String(note));
    dialog->addTextEditor(
        "roundRobin",
        roundRobin.joinIntoString(","),
        "Round-robin note numbers");
    dialog->addTextEditor(
        "output",
        entry->outputGroup,
        "Output group");
    dialog->addButton(
        "Apply",
        1,
        juce::KeyPress(juce::KeyPress::returnKey));
    dialog->addButton(
        "Cancel",
        0,
        juce::KeyPress(juce::KeyPress::escapeKey));
    dialog->centreAroundComponent(&midiEditor, 460, 430);
    const auto mapId = map->id;
    const auto entryId = entry->id;
    const juce::Component::SafePointer<juce::AlertWindow> dialogSafe(
        dialog);
    dialog->enterModalState(
        true,
        juce::ModalCallbackFunction::create(
            [safe = juce::Component::SafePointer<MainComponent>(this),
             dialogSafe,
             mapId,
             entryId](int result)
            {
                if (safe == nullptr || dialogSafe == nullptr || result != 1)
                    return;
                auto before = ProjectMidiResources::fromProject(
                    safe->project);
                auto after = before;
                const auto editableMap = std::find_if(
                    after.drumMaps.begin(),
                    after.drumMaps.end(),
                    [&mapId](const auto& candidate)
                    {
                        return candidate.id == mapId;
                    });
                if (editableMap == after.drumMaps.end())
                {
                    safe->showError(
                        "Drum map edit failed",
                        "The drum map is no longer available.");
                    return;
                }
                const auto editableEntry = std::find_if(
                    editableMap->entries.begin(),
                    editableMap->entries.end(),
                    [&entryId](const auto& candidate)
                    {
                        return candidate.id == entryId;
                    });
                if (editableEntry == editableMap->entries.end())
                {
                    safe->showError(
                        "Drum map edit failed",
                        "The drum-map entry is no longer available.");
                    return;
                }
                editableEntry->name = dialogSafe->getTextEditorContents("name").trim();
                editableEntry->articulation = dialogSafe
                    ->getTextEditorContents("articulation")
                    .trim();
                editableEntry->chokeGroup = dialogSafe
                    ->getTextEditorContents("choke")
                    .trim();
                const auto cymbal = cymbalStateFromString(
                    dialogSafe->getTextEditorContents("cymbal").trim());
                if (!cymbal.has_value())
                {
                    safe->showError(
                        "Drum map edit failed",
                        "Cymbal state must be none, edge, bow, bell, choke, open, closed, or pedal.");
                    return;
                }
                editableEntry->cymbalState = *cymbal;
                editableEntry->footControlCC = dialogSafe
                    ->getTextEditorContents("foot")
                    .getIntValue();
                editableEntry->outputGroup = dialogSafe
                    ->getTextEditorContents("output")
                    .trim();
                editableEntry->roundRobinNotes.clear();
                const auto tokens = juce::StringArray::fromTokens(
                    dialogSafe->getTextEditorContents("roundRobin"),
                    ", ",
                    {});
                for (const auto& token : tokens)
                    if (token.trim().isNotEmpty())
                        editableEntry->roundRobinNotes.push_back(
                            token.getIntValue());
                juce::String validationError;
                if (!DrumMap::fromVar(
                         editableMap->toVar(),
                         validationError)
                         .has_value())
                {
                    safe->showError(
                        "Drum map edit failed",
                        validationError);
                    return;
                }
                if (safe->perform(
                        std::make_unique<SetProjectMidiResourcesCommand>(
                            std::move(before),
                            std::move(after),
                            "Edit drum map")))
                    safe->setStatus("Updated drum-map entry.");
            }),
        true);
}

void MainComponent::humanizeSelectedMidiClip()
{
    const auto* clip = project.findMidiClip(selectedClipId);
    if (clip == nullptr)
    {
        setStatus("Select a MIDI clip before humanizing.", true);
        return;
    }
    auto* dialog = new juce::AlertWindow(
        "Deterministic MIDI humanization",
        "The saved seed and exact note results are portable across supported platforms.",
        juce::MessageBoxIconType::NoIcon);
    dialog->addTextEditor(
        "seed",
        juce::String(
            static_cast<juce::uint64>(
                clip->humanizeSeed == 0
                    ? 1
                    : clip->humanizeSeed)),
        "Seed");
    dialog->addTextEditor(
        "timing",
        juce::String(
            clip->humanizeTimingTicks == 0
                ? 12
                : clip->humanizeTimingTicks),
        "Maximum timing ticks (960 per beat)");
    dialog->addTextEditor(
        "velocity",
        juce::String(
            clip->humanizeVelocity == 0
                ? 8
                : clip->humanizeVelocity),
        "Maximum velocity change");
    dialog->addButton(
        "Apply",
        1,
        juce::KeyPress(juce::KeyPress::returnKey));
    dialog->addButton(
        "Cancel",
        0,
        juce::KeyPress(juce::KeyPress::escapeKey));
    dialog->centreAroundComponent(&midiEditor, 460, 270);
    const auto trackId = selectedTrackId;
    const auto clipId = selectedClipId;
    const juce::Component::SafePointer<juce::AlertWindow> dialogSafe(
        dialog);
    dialog->enterModalState(
        true,
        juce::ModalCallbackFunction::create(
            [safe = juce::Component::SafePointer<MainComponent>(this),
             dialogSafe,
             trackId,
             clipId](int result)
            {
                if (safe == nullptr || dialogSafe == nullptr || result != 1)
                    return;
                const auto* current = safe->project.findMidiClip(clipId);
                if (current == nullptr)
                    return;
                const auto seedText = dialogSafe
                    ->getTextEditorContents("seed")
                    .trim()
                    .toStdString();
                std::uint64_t seedValue = 0;
                const auto seedConversion = std::from_chars(
                    seedText.data(),
                    seedText.data() + seedText.size(),
                    seedValue);
                if (seedText.empty()
                    || seedConversion.ec != std::errc {}
                    || seedConversion.ptr
                        != seedText.data() + seedText.size())
                {
                    safe->showError(
                        "Humanization failed",
                        "Seed must be an unsigned 64-bit decimal integer.");
                    return;
                }
                MidiHumanizeSettings settings;
                settings.seed = seedValue;
                settings.maximumTimingTicks = dialogSafe
                    ->getTextEditorContents("timing")
                    .getIntValue();
                settings.maximumVelocityChange = dialogSafe
                    ->getTextEditorContents("velocity")
                    .getIntValue();
                if (settings.maximumTimingTicks < 0
                    || settings.maximumTimingTicks > 960
                    || settings.maximumVelocityChange < 0
                    || settings.maximumVelocityChange > 127)
                {
                    safe->showError(
                        "Humanization failed",
                        "Timing must be 0-960 ticks and velocity change must be 0-127.");
                    return;
                }
                auto after = humanizeMidiClip(*current, settings);
                safe->editMidiClip(
                    trackId,
                    *current,
                    after,
                    "Humanize MIDI notes");
                safe->setStatus(
                    "Applied deterministic MIDI humanization with seed "
                    + juce::String(
                        static_cast<juce::uint64>(seedValue))
                    + ".");
            }),
        true);
}

void MainComponent::applyMidiRoutingTemplate(
    const juce::String& templateId)
{
    const auto* routing = project.findMidiRoutingTemplate(templateId);
    if (routing == nullptr)
    {
        setStatus("The selected MIDI routing template is unavailable.", true);
        return;
    }
    if (perform(std::make_unique<ApplyMidiRoutingTemplateCommand>(
            selectedTrackId,
            *routing)))
        setStatus("Applied MIDI routing template " + routing->name + ".");
}

void MainComponent::moveClip(const juce::String& clipId,
                             const juce::String& destinationTrackId,
                             double startSeconds)
{
    if (const auto* midi = project.findMidiClip(clipId))
    {
        const auto* source = project.findTrackContainingMidiClip(clipId);
        const auto* destination = project.findTrack(destinationTrackId);
        if (source == nullptr || destination == nullptr || destination->parentTrackId.isNotEmpty()
            || (destination->type != TrackType::midi && destination->type != TrackType::instrument)
            || !std::isfinite(startSeconds))
        {
            showError("Move MIDI clip", "Choose a top-level MIDI or instrument track and a finite clip position.");
            return;
        }
        const auto sourceId = source->id;
        const auto destinationId = destination->id;
        const auto before = *midi;
        auto after = before;
        after.startBeats = project.beatsAt(std::max(0.0, startSeconds));
        if (sourceId == destinationId)
            editMidiClip(sourceId, before, after, "Move MIDI clip");
        else
        {
            std::vector<std::unique_ptr<ProjectCommand>> commands;
            commands.push_back(std::make_unique<DeleteMidiClipCommand>(before.id));
            commands.push_back(std::make_unique<AddMidiClipCommand>(destinationId, after));
            if (perform(std::make_unique<BatchProjectCommand>("Move MIDI clip", std::move(commands))))
                selectClip(destinationId, after.id);
        }
        return;
    }
    const auto* clip = project.findClip(clipId);
    const auto* sourceTrack = project.findTrackContainingClip(clipId);
    if (clip == nullptr || sourceTrack == nullptr)
        return;

    const auto* group = project.editGroupForTrack(sourceTrack->id);
    if (group != nullptr
        && group->enabled
        && project.rootTrackId(sourceTrack->id)
            != project.rootTrackId(destinationTrackId))
    {
        setStatus("Unlink this track before moving a phase-locked clip to another track.", true);
        return;
    }

    const auto reference = clip->startSeconds + clip->durationSeconds * 0.5;
    const auto linked = linkedClipsAt(clipId, reference);
    if (!linked.isComplete())
    {
        setStatus("Every linked track needs an active clip for a phase-locked move.", true);
        return;
    }

    const auto delta = clampLinkedMoveDelta(
        project,
        linked,
        startSeconds - clip->startSeconds);
    std::vector<std::unique_ptr<ProjectCommand>> commands;
    for (const auto& linkedId : linked.clipIds)
    {
        const auto* linkedClip = project.findClip(linkedId);
        const auto* linkedTrack = project.findTrackContainingClip(linkedId);
        if (linkedClip == nullptr || linkedTrack == nullptr)
            continue;
        commands.push_back(std::make_unique<MoveClipCommand>(
            linkedId,
            linkedClip->startSeconds + delta,
            linkedId == clipId ? destinationTrackId : linkedTrack->id));
    }
    if (perform(std::make_unique<BatchProjectCommand>(
            linked.isLinked() ? "Move linked clips" : "Move clip",
            std::move(commands))))
        selectClip(destinationTrackId, clipId);
}

void MainComponent::trimClip(const juce::String& clipId,
                             double startSeconds,
                             double sourceOffsetSeconds,
                             double durationSeconds)
{
    const auto* clip = project.findClip(clipId);
    if (clip == nullptr)
        return;

    const auto reference = clip->startSeconds + clip->durationSeconds * 0.5;
    const auto linked = linkedClipsAt(clipId, reference);
    if (!linked.isComplete())
    {
        setStatus("Every linked track needs an active clip for a phase-locked trim.", true);
        return;
    }

    const auto startDelta = startSeconds - clip->startSeconds;
    const auto sourceDelta = sourceOffsetSeconds - clip->sourceOffsetSeconds;
    const auto durationDelta = durationSeconds - clip->durationSeconds;
    std::vector<std::unique_ptr<ProjectCommand>> commands;
    for (const auto& linkedId : linked.clipIds)
    {
        const auto* linkedClip = project.findClip(linkedId);
        if (linkedClip == nullptr)
            continue;

        if (std::abs(startDelta) > 0.0001)
        {
            commands.push_back(std::make_unique<TrimClipCommand>(
                linkedId,
                linkedClip->startSeconds + startDelta,
                linkedClip->sourceOffsetSeconds + sourceDelta,
                linkedClip->durationSeconds - startDelta));
        }
        else
        {
            commands.push_back(std::make_unique<TrimClipCommand>(
                linkedId,
                linkedClip->startSeconds,
                linkedClip->sourceOffsetSeconds,
                linkedClip->durationSeconds + durationDelta));
        }
    }
    perform(std::make_unique<BatchProjectCommand>(
        linked.isLinked() ? "Trim linked clips" : "Trim clip",
        std::move(commands)));
}

void MainComponent::quantizeSelectedGroup()
{
    const auto* clip = project.findClip(selectedClipId);
    const auto* track = project.findTrackContainingClip(selectedClipId);
    const auto* group = track != nullptr ? project.editGroupForTrack(track->id) : nullptr;
    if (clip == nullptr || track == nullptr || group == nullptr || !group->enabled)
    {
        setStatus("Select a clip on a linked track before quantizing.", true);
        return;
    }
    if (std::any_of(group->protectedAnchorsSeconds.cbegin(),
                    group->protectedAnchorsSeconds.cend(),
                    [clip](double anchor)
                    {
                        return anchor >= clip->startSeconds
                            && anchor <= clip->endSeconds();
                    }))
    {
        setStatus("This edit is protected by an anchor inside the selected clip.", true);
        return;
    }

    const auto referenceTime = clip->startSeconds + clip->durationSeconds * 0.5;
    const auto* timingClip = studio::activeClipAt(
        project,
        group->timingReferenceTrackId,
        referenceTime);
    auto timingEventSeconds = timingClip != nullptr
        ? timingClip->startSeconds
        : clip->startSeconds;
    if (timingClip != nullptr && !timingClip->transientSourceSeconds.empty())
    {
        const auto expectedSource = timingClip->sourceSecondsAt(
            juce::jlimit(0.0,
                         timingClip->durationSeconds,
                         referenceTime - timingClip->startSeconds));
        const auto transient = std::min_element(
            timingClip->transientSourceSeconds.cbegin(),
            timingClip->transientSourceSeconds.cend(),
            [expectedSource](double left, double right)
            {
                return std::abs(left - expectedSource)
                    < std::abs(right - expectedSource);
            });
        timingEventSeconds = timingClip->startSeconds
            + timingClip->timelineOffsetForSourceSeconds(*transient);
    }

    const auto meter = project.meterAt(timingEventSeconds);
    const auto beatStep = 4.0 / static_cast<double>(meter.denominator);
    const auto currentBeat = project.beatsAt(timingEventSeconds);
    const auto targetBeat = std::round(currentBeat / beatStep) * beatStep;
    const auto targetSeconds = project.secondsAtBeat(targetBeat);
    const auto destination = clip->startSeconds
        + (targetSeconds - timingEventSeconds) * group->quantizeStrength;
    if (std::abs(destination - clip->startSeconds) < 0.0001)
    {
        setStatus("The linked edit is already on the selected grid.");
        return;
    }
    moveClip(clip->id, track->id, destination);
}

void MainComponent::analyseClipTransients(const juce::String& clipId)
{
    updateLinkedClips(
        clipId,
        "Detect transients",
        [this](AudioClip& after, const AudioClip& before, juce::String& error)
        {
            after.transientSourceSeconds = audioEngine.analyseTransients(before,
                                                                         error);
            return error.isEmpty();
        });
}

void MainComponent::setClipStretchMode(const juce::String& clipId,
                                       StretchMode mode)
{
    updateLinkedClips(
        clipId,
        "Change stretch mode",
        [mode](AudioClip& after, const AudioClip&, juce::String&)
        {
            after.stretchMode = mode;
            return true;
        });
}

void MainComponent::setClipPlaybackRate(const juce::String& clipId, double rate)
{
    updateLinkedClips(
        clipId,
        "Change playback rate",
        [rate](AudioClip& after, const AudioClip& before, juce::String& error)
        {
            if (!std::isfinite(rate) || rate < 0.25 || rate > 4.0)
            {
                error = "Choose a playback rate between 0.25x and 4x.";
                return false;
            }
            const auto stretched = ArrangementEditing::stretchClip(before, before.sourceSpanSeconds() / rate, error);
            if (!stretched)
                return false;
            after = *stretched;
            return true;
        });
}

void MainComponent::warpClipTransient(const juce::String& clipId,
                                      double timelineSeconds)
{
    const auto* selected = project.findClip(clipId);
    if (selected == nullptr
        || timelineSeconds <= selected->startSeconds
        || timelineSeconds >= selected->endSeconds())
    {
        setStatus("Place the playhead inside the clip before adding a warp marker.", true);
        return;
    }
    const auto timelineOffset = timelineSeconds - selected->startSeconds;
    updateLinkedClips(
        clipId,
        "Warp linked transients",
        [timelineOffset](AudioClip& after,
                         const AudioClip& before,
                         juce::String& error)
        {
            if (before.transientSourceSeconds.empty())
            {
                error = "Detect transients on every linked clip before warping.";
                return false;
            }
            const auto currentSource = before.sourceSecondsAt(timelineOffset);
            const auto nearest = std::min_element(
                before.transientSourceSeconds.cbegin(),
                before.transientSourceSeconds.cend(),
                [currentSource](double left, double right)
                {
                    return std::abs(left - currentSource)
                        < std::abs(right - currentSource);
                });
            after.warpMarkers.erase(
                std::remove_if(after.warpMarkers.begin(),
                               after.warpMarkers.end(),
                               [timelineOffset](const auto& marker)
                               {
                                   return std::abs(marker.timelineOffsetSeconds
                                                   - timelineOffset)
                                       < 0.001;
                               }),
                after.warpMarkers.end());
            after.warpMarkers.push_back({ timelineOffset, *nearest });
            std::stable_sort(after.warpMarkers.begin(),
                             after.warpMarkers.end(),
                             [](const auto& left, const auto& right)
                             {
                                 return left.timelineOffsetSeconds
                                     < right.timelineOffsetSeconds;
                             });
            return true;
        });
}

void MainComponent::setClipFade(const juce::String& clipId,
                                double timelineSeconds,
                                bool fadeIn)
{
    const auto* selected = project.findClip(clipId);
    if (selected == nullptr)
        return;
    const auto offset = juce::jlimit(0.0,
                                     selected->durationSeconds,
                                     timelineSeconds - selected->startSeconds);
    updateLinkedClips(
        clipId,
        fadeIn ? "Set linked fade in" : "Set linked fade out",
        [offset, fadeIn](AudioClip& after,
                         const AudioClip& before,
                         juce::String&)
        {
            if (fadeIn)
                after.fadeInSeconds = juce::jlimit(0.0,
                                                   before.durationSeconds,
                                                   offset);
            else
                after.fadeOutSeconds = juce::jlimit(
                    0.0,
                    before.durationSeconds,
                    before.durationSeconds - offset);
            return true;
        });
}

void MainComponent::setClipGain(
    const juce::String& clipId,
    float gainDecibels)
{
    const auto* clip = project.findClip(clipId);
    const auto* track = project.findTrackContainingClip(clipId);
    if (clip == nullptr || track == nullptr)
        return;
    auto after = *clip;
    after.gainDecibels = juce::jlimit(
        -60.0f,
        24.0f,
        gainDecibels);
    perform(std::make_unique<SetClipStateCommand>(
        track->id,
        *clip,
        after,
        "Change clip gain"));
}

void MainComponent::setClipFadeGesture(
    const juce::String& clipId,
    bool fadeIn,
    double durationSeconds,
    float curve)
{
    updateLinkedClips(
        clipId,
        fadeIn ? "Change clip fade in" : "Change clip fade out",
        [fadeIn, durationSeconds, curve](
            AudioClip& after,
            const AudioClip&,
            juce::String&)
        {
            if (fadeIn)
            {
                after.fadeInSeconds = juce::jlimit(
                    0.0,
                    after.durationSeconds,
                    durationSeconds);
                after.fadeInCurve = juce::jlimit(-1.0f,
                                                 1.0f,
                                                 curve);
            }
            else
            {
                after.fadeOutSeconds = juce::jlimit(
                    0.0,
                    after.durationSeconds,
                    durationSeconds);
                after.fadeOutCurve = juce::jlimit(-1.0f,
                                                  1.0f,
                                                  curve);
            }
            return true;
        });
}

void MainComponent::toggleClipMute(const juce::String& clipId)
{
    const auto* clip = project.findClip(clipId);
    const auto* track = project.findTrackContainingClip(clipId);
    if (clip == nullptr || track == nullptr)
        return;
    auto after = *clip;
    after.muted = !after.muted;
    perform(std::make_unique<SetClipStateCommand>(
        track->id,
        *clip,
        after,
        after.muted ? "Mute clip" : "Unmute clip"));
}

void MainComponent::createClipCrossfade(const juce::String& clipId)
{
    const auto* selected = project.findClip(clipId);
    if (selected == nullptr)
        return;
    const auto linked = linkedClipsAt(
        clipId,
        selected->startSeconds + selected->durationSeconds * 0.5);
    if (!linked.isComplete())
    {
        setStatus("Every linked track needs an active clip before creating crossfades.", true);
        return;
    }
    std::vector<std::unique_ptr<ProjectCommand>> commands;
    for (const auto& linkedId : linked.clipIds)
    {
        const auto* current = project.findClip(linkedId);
        const auto* track = project.findTrackContainingClip(linkedId);
        if (current == nullptr || track == nullptr)
            continue;
        const AudioClip* next = nullptr;
        for (const auto& candidate : track->clips)
        {
            if (candidate.startSeconds <= current->startSeconds)
                continue;
            if (next == nullptr || candidate.startSeconds < next->startSeconds)
                next = &candidate;
        }
        if (next == nullptr)
        {
            setStatus("Crossfades require a following clip on every linked track.", true);
            return;
        }

        const auto existingOverlap = current->endSeconds() - next->startSeconds;
        const auto overlap = existingOverlap > 0.0
            ? existingOverlap
            : std::min({ 0.01,
                         current->durationSeconds * 0.5,
                         next->durationSeconds * 0.5 });
        auto currentAfter = *current;
        currentAfter.fadeOutSeconds = std::max(currentAfter.fadeOutSeconds,
                                               overlap);
        auto nextAfter = *next;
        if (existingOverlap <= 0.0)
            nextAfter.startSeconds = current->endSeconds() - overlap;
        nextAfter.fadeInSeconds = std::max(nextAfter.fadeInSeconds,
                                          overlap);
        commands.push_back(std::make_unique<SetClipStateCommand>(
            track->id,
            *current,
            currentAfter,
            "Create crossfade"));
        commands.push_back(std::make_unique<SetClipStateCommand>(
            track->id,
            *next,
            nextAfter,
            "Create crossfade"));
    }
    perform(std::make_unique<BatchProjectCommand>(
        linked.isLinked() ? "Create linked crossfades" : "Create crossfade",
        std::move(commands)));
}

void MainComponent::toggleClipPolarity(const juce::String& clipId)
{
    updateLinkedClips(
        clipId,
        "Invert clip polarity",
        [](AudioClip& after, const AudioClip& before, juce::String&)
        {
            after.polarityInverted = !before.polarityInverted;
            return true;
        });
}

void MainComponent::toggleClipReverse(const juce::String& clipId)
{
    updateLinkedClips(
        clipId,
        "Reverse clip",
        [](AudioClip& after, const AudioClip& before, juce::String&)
        {
            after.reversed = !before.reversed;
            return true;
        });
}

juce::Result MainComponent::runClipRender(
    const juce::String& label,
    std::function<juce::Result(const juce::File&, AudioClip&)> render,
    std::function<bool(const AudioClip&)> commit)
{
    if (exportInProgress || hasActiveRecordingTargets() || recordingFinalizationInProgress || audioEngine.isRecording())
        return juce::Result::fail("Stop and finalize recording or the current render before rendering clips.");
    const auto folder = projectPackage.exists() ? projectPackage.getChildFile("media")
        : juce::File::getSpecialLocation(juce::File::userMusicDirectory).getChildFile("Studio Duo Rendered");
    if (const auto created = folder.createDirectory(); created.failed())
        return created;
    const auto destination = folder.getChildFile("Render-" + juce::Uuid().toString() + ".wav");
    exportInProgress = true;
    shutdownRequestedDuringExport = false;
    audioEngine.pause();
    if (!audioEngine.resetPluginProcessing())
    {
        exportInProgress = false;
        return juce::Result::fail("Could not reset live plugin pipelines before rendering.");
    }
    stopTimer();
    exportInputBlocker.setVisible(true);
    exportInputBlocker.toFront(false);
    exportInputBlocker.grabKeyboardFocus();
    exportInputBlocker.enterModalState(true);
    setStatus(label + "...");
    const auto safe = juce::Component::SafePointer<MainComponent>(this);
    exportWorker.addJob([safe, label, destination, renderJob = std::move(render), commitJob = std::move(commit)]() mutable
    {
        AudioClip clip;
        const auto result = renderJob(destination, clip);
        juce::MessageManager::callAsync(
            [safe, label, destination, result, renderedClip = std::move(clip), commitEdit = std::move(commitJob)]() mutable
        {
            const auto cleanup = [&]
            {
                if (destination.existsAsFile() && !destination.deleteFile())
                    logError("arrangement-render.cleanup", "Could not remove incomplete render: " + destination.getFullPathName());
            };
            if (safe == nullptr)
            {
                cleanup();
                return;
            }
            safe->exportInputBlocker.exitModalState(0);
            safe->exportInputBlocker.setVisible(false);
            safe->startTimerHz(30);
            safe->exportInProgress = false;
            if (result.failed())
            {
                cleanup();
                safe->showError(label + " failed", result.getErrorMessage());
            }
            else if (!commitEdit(renderedClip))
                cleanup();
            else
                safe->setStatus(label + " complete. Original media preserved; Undo is available.");
            const auto quitAfterRender = safe->shutdownRequestedDuringExport;
            safe->shutdownRequestedDuringExport = false;
            if (quitAfterRender)
                juce::MessageManager::callAsync([]
                {
                    if (auto* app = juce::JUCEApplicationBase::getInstance())
                        app->systemRequestedQuit();
                });
        });
    });
    return juce::Result::ok();
}

void MainComponent::bounceSelectedClips(bool inPlace)
{
    if (exportInProgress || hasActiveRecordingTargets() || recordingFinalizationInProgress)
    {
        setStatus("Stop recording or rendering before bouncing clips.", true);
        return;
    }
    auto ids = timeline.selectedClipIds();
    if (ids.empty() && selectedClipId.isNotEmpty())
        ids.push_back(selectedClipId);
    juce::String error;
    auto plan = ArrangementRender::prepareBounce(project, ids, inPlace, error);
    if (!plan)
    {
        setStatus(error, true);
        return;
    }
    auto requests = pluginRuntimeRequests(plan->project);
    if (!requests.empty())
    {
        const auto projectId = project.id;
        const auto revision = projectRevision;
        std::vector<juce::String> captureTracks;
        for (const auto& request : requests)
            if (std::find(captureTracks.begin(), captureTracks.end(), request.trackId) == captureTracks.end())
                captureTracks.push_back(request.trackId);
        const auto captures = audioEngine.capturePluginStates(2000, captureTracks);
        if (project.id != projectId || projectRevision != revision)
        {
            setStatus("The project changed during processor state capture. Retry the bounce.", true);
            return;
        }
        plan = ArrangementRender::prepareBounce(project, ids, inPlace, error);
        if (!plan)
        {
            setStatus(error, true);
            return;
        }
        requests = pluginRuntimeRequests(plan->project);
        for (const auto& capture : captures)
        {
            const auto target = std::find_if(requests.begin(), requests.end(),
                [&](const auto& request) { return request.insertId == capture.insertId; });
            if (capture.insertId.isEmpty() || (target != requests.end()
                && capture.result.failed() && !capture.preservePreviousState))
            {
                setStatus("Could not capture processor state: " + capture.result.getErrorMessage(), true);
                return;
            }
            if (target != requests.end() && capture.result.wasOk())
                target->state = capture.state;
        }
    }
    const auto sharedPlan = std::make_shared<ArrangementRenderPlan>(std::move(*plan));
    const auto rate = audioEngine.currentSampleRate();
    const auto started = runClipRender(inPlace ? "Bounce in place" : "Bounce to track",
        [sharedPlan, rate, renderRequests = std::move(requests)](const auto& file, auto& clip) mutable
        {
            return ArrangementRender::render(*sharedPlan, file, rate, std::move(renderRequests), clip);
        },
        [this, sharedPlan](const auto& clip)
        {
            juce::String commitError;
            auto command = ArrangementRender::commit(project, *sharedPlan, clip, commitError);
            if (!command)
            {
                setStatus(commitError, true);
                return false;
            }
            if (!performPreparedRender(std::move(command)))
                return false;
            selectClip(sharedPlan->destinationTrackId.isNotEmpty() ? sharedPlan->destinationTrackId
                                                                 : sharedPlan->renderedTrack.id, clip.id);
            return true;
        });
    if (started.failed())
        setStatus(started.getErrorMessage(), true);
}

void MainComponent::freezeTrack(const juce::String& id)
{
    if (exportInProgress || hasActiveRecordingTargets() || recordingFinalizationInProgress)
    {
        setStatus("Stop recording or rendering before freezing tracks.", true);
        return;
    }
    juce::String error;
    if (!projectPackage.exists())
    {
        setStatus("Save the project before freezing tracks so processor states and rendered media remain recoverable.", true);
        return;
    }
    auto plan = ArrangementRender::prepareFreeze(project, id, error);
    if (!plan)
    {
        setStatus(error, true);
        return;
    }
    std::set<juce::String> captureIds;
    for (const auto& track : plan->project.tracks)
        if (plan->project.isTrackActive(track.id) && !track.inserts.empty())
            captureIds.insert(track.id);
    const auto subtree = ArrangementEditing::trackSubtreeIds(project, { id });
    for (const auto& status : audioEngine.pluginRuntimeStatuses())
        if (status.state == StudioAudioEngine::PluginRuntimeStatus::State::ready
            && std::find(subtree.begin(), subtree.end(), status.trackId) != subtree.end())
            captureIds.insert(status.trackId);
    const std::vector<juce::String> activeTracks(captureIds.begin(), captureIds.end());
    if (!captureCurrentPluginStates(activeTracks, error))
    {
        setStatus(error, true);
        return;
    }
    plan = ArrangementRender::prepareFreeze(project, id, error);
    if (!plan)
    {
        setStatus(error, true);
        return;
    }
    auto sharedPlan = std::make_shared<ArrangementRenderPlan>(std::move(*plan));
    const auto rate = audioEngine.currentSampleRate();
    auto requests = pluginRuntimeRequests(sharedPlan->project);
    const auto started = runClipRender("Freeze track",
        [sharedPlan, rate, renderRequests = std::move(requests)](const auto& file, auto& clip) mutable
        {
            return ArrangementRender::render(*sharedPlan, file, rate, std::move(renderRequests), clip);
        },
        [this, sharedPlan](const auto& clip)
        {
            juce::String commitError;
            auto command = ArrangementRender::commit(project, *sharedPlan, clip, commitError);
            if (!command)
            {
                setStatus(commitError, true);
                return false;
            }
            if (!performPreparedRender(std::move(command)))
                return false;
            selectTrack(sharedPlan->renderedTrack.id);
            return true;
        });
    if (started.failed())
        setStatus(started.getErrorMessage(), true);
}

void MainComponent::unfreezeTrack(const juce::String& id)
{
    if (exportInProgress || hasActiveRecordingTargets() || recordingFinalizationInProgress)
    {
        setStatus("Stop recording or rendering before unfreezing tracks.", true);
        return;
    }
    const auto sourceId = project.frozenSourceTrackId(id);
    juce::String error;
    auto command = ArrangementRender::unfreeze(project, id, error);
    if (!command)
        setStatus(error, true);
    else if (perform(std::move(command)))
    {
        selectTrack(sourceId);
        setStatus("Unfroze " + project.findTrack(sourceId)->name + ".");
    }
}

void MainComponent::showClipEffects(const juce::String& id)
{
    const auto* clip = project.findClip(id);
    const auto* track = project.findTrackContainingClip(id);
    if (clip == nullptr || track == nullptr || project.isTrackFrozen(track->id))
    {
        setStatus("Select an editable audio clip, or unfreeze its track first.", true);
        return;
    }
    if (exportInProgress || hasActiveRecordingTargets() || recordingFinalizationInProgress)
    {
        setStatus("Stop recording or rendering before opening clip effects.", true);
        return;
    }
    auto editor = std::make_unique<ClipEffectsComponent>(project, *clip, pluginCatalog,
        [this](const auto& effects) { return pluginRuntimeRequests(effects); });
    const auto safe = juce::Component::SafePointer<MainComponent>(this);
    const auto editorSafe = juce::Component::SafePointer<ClipEffectsComponent>(editor.get());
    editor->onApply = [safe, original = *clip, trackId = track->id, projectId = project.id](ClipEffectsSettings settings)
    {
        if (safe == nullptr || safe->project.id != projectId)
            return juce::Result::fail("The clip's source project is no longer available.");
        const auto context = safe->project;
        const auto rate = safe->audioEngine.currentSampleRate();
        return safe->runClipRender("Render clip FX",
            [context, original, effectsSettings = std::move(settings), rate](const auto& file, auto& output)
            {
                return ArrangementRender::applyClipEffects(context, original, effectsSettings, file, rate, output);
            },
            [safe, original, trackId, projectId](const auto& processed)
            {
                const auto* current = safe != nullptr ? safe->project.findClip(original.id) : nullptr;
                if (safe == nullptr || safe->project.id != projectId || current == nullptr
                    || juce::JSON::toString(current->toVar()) != juce::JSON::toString(original.toVar()))
                {
                    if (safe != nullptr)
                        safe->setStatus("The clip changed during rendering. The effect was not applied.", true);
                    return false;
                }
                return safe->performPreparedRender(std::make_unique<SetClipStateCommand>(
                    trackId, original, processed, "Apply clip FX"));
            });
    };
    editor->onClose = [editorSafe]
    {
        if (editorSafe != nullptr)
            if (auto* callout = editorSafe->findParentComponentOfClass<juce::CallOutBox>())
                callout->dismiss();
    };
    juce::CallOutBox::launchAsynchronously(std::move(editor), clipEffectsButton.isShowing()
        ? clipEffectsButton.getScreenBounds() : timeline.getScreenBounds().withSizeKeepingCentre(1, 1), nullptr);
}

void MainComponent::consolidateClip(const juce::String& clipId)
{
    if (hasActiveRecordingTargets() || recordingFinalizationInProgress)
    {
        setStatus("Stop and finalize recording before consolidating clips.", true);
        return;
    }
    const auto* selected = project.findClip(clipId);
    if (selected == nullptr)
        return;
    const auto linked = linkedClipsAt(
        clipId,
        selected->startSeconds + selected->durationSeconds * 0.5);
    if (!linked.isComplete())
    {
        setStatus("Every linked track needs an active clip before consolidation.", true);
        return;
    }
    auto folder = projectPackage.exists()
        ? projectPackage.getChildFile("media")
        : juce::File::getSpecialLocation(juce::File::userMusicDirectory)
              .getChildFile("Studio Duo Consolidated");
    if (const auto result = folder.createDirectory(); result.failed())
    {
        showError("Consolidation failed", result.getErrorMessage());
        return;
    }

    std::vector<juce::File> createdFiles;
    std::vector<std::unique_ptr<ProjectCommand>> commands;
    for (const auto& linkedId : linked.clipIds)
    {
        const auto* current = project.findClip(linkedId);
        const auto* track = project.findTrackContainingClip(linkedId);
        if (current == nullptr || track == nullptr)
            continue;
        const auto destination = folder.getNonexistentChildFile(
            juce::File::createLegalFileName(current->name) + "-consolidated",
            ".wav",
            false);
        const auto renderResult = audioEngine.renderClipToWav(
            *current,
            destination,
            audioEngine.currentSampleRate());
        if (renderResult.failed())
        {
            for (const auto& file : createdFiles)
                file.deleteFile();
            showError("Consolidation failed", renderResult.getErrorMessage());
            return;
        }
        createdFiles.push_back(destination);

        auto after = *current;
        after.name += " consolidated";
        after.sourceFile = destination;
        after.sourceHash =
            juce::SHA256(destination).toHexString();
        after.sourceOffsetSeconds = 0.0;
        after.sourceLengthSeconds = current->durationSeconds;
        after.sourceRangeStartSeconds = 0.0;
        after.sourceRangeEndSeconds = current->durationSeconds;
        after.playbackRate = 1.0;
        after.fadeInSeconds = 0.0;
        after.fadeOutSeconds = 0.0;
        after.polarityInverted = false;
        after.reversed = false;
        after.warpMarkers.clear();
        after.transientSourceSeconds.clear();
        after.gainDecibels = 0.0f;
        commands.push_back(std::make_unique<SetClipStateCommand>(
            track->id,
            *current,
            after,
            "Consolidate clip"));
    }
    if (!perform(std::make_unique<BatchProjectCommand>(
            linked.isLinked() ? "Consolidate linked clips" : "Consolidate clip",
            std::move(commands))))
    {
        for (const auto& file : createdFiles)
            file.deleteFile();
    }
}

void MainComponent::undo()
{
    if (hasActiveRecordingTargets() || recordingFinalizationInProgress)
    {
        setStatus("Stop and finalize recording before undoing edits.", true);
        return;
    }

    if (!commandStack.undo(project))
        return;

    selectedClipId.clear();
    projectChanged();
}

void MainComponent::redo()
{
    if (hasActiveRecordingTargets() || recordingFinalizationInProgress)
    {
        setStatus("Stop and finalize recording before redoing edits.", true);
        return;
    }

    juce::String error;
    if (!commandStack.redo(project, error))
    {
        if (error.isNotEmpty())
            showError("Redo failed", error);
        return;
    }

    selectedClipId.clear();
    projectChanged();
}

void MainComponent::toggleExclusiveSolo(const juce::String& trackId)
{
    const auto* selected = project.findTrack(trackId);
    if (selected == nullptr || selected->type == TrackType::master)
        return;
    if (!project.isTrackMixEditable(trackId))
    {
        setStatus("Unfreeze the original before changing its solo controls.", true);
        return;
    }

    const auto shouldSolo = !selected->solo;
    std::vector<std::unique_ptr<ProjectCommand>> commands;
    for (const auto& track : project.tracks)
    {
        if (track.type == TrackType::master || !project.isTrackMixEditable(track.id))
            continue;
        const auto nextSolo = shouldSolo && track.id == trackId;
        if (track.solo == nextSolo)
            continue;
        auto before = TrackMixState::fromTrack(track);
        auto after = before;
        after.solo = nextSolo;
        commands.push_back(std::make_unique<SetTrackMixCommand>(
            track.id,
            before,
            after));
    }
    if (!commands.empty())
    {
        perform(std::make_unique<BatchProjectCommand>(
            shouldSolo ? "Solo track" : "Clear solo",
            std::move(commands)));
    }
}

void MainComponent::selectTrack(const juce::String& trackId)
{
    if (trackId != selectedTrackId)
        replacementInsertId.clear();
    selectedTrackId = trackId;
    selectedClipId.clear();
    timeline.setSelection(selectedTrackId, selectedClipId);
    midiEditor.setSelection(selectedTrackId, selectedClipId);
    mixer->setSelection(selectedTrackId);
    routingPanel->setTrack(selectedTrackId);
    insertPanel->setTrack(selectedTrackId);
    updateInspector();
    resized();
}

void MainComponent::selectClip(const juce::String& trackId, const juce::String& clipId)
{
    selectedTrackId = trackId;
    selectedClipId = clipId;
    timeline.setSelection(selectedTrackId, selectedClipId);
    midiEditor.setSelection(selectedTrackId, selectedClipId);
    mixer->setSelection(selectedTrackId);
    routingPanel->setTrack(selectedTrackId);
    insertPanel->setTrack(selectedTrackId);
    updateInspector();
    resized();
}

void MainComponent::updateInspector()
{
    const auto* track = project.findTrack(selectedTrackId);
    const auto* selectedAudio = project.findClip(selectedClipId);
    clipEffectsButton.setVisible(selectedAudio != nullptr);
    clipEffectsButton.setEnabled(track != nullptr && !project.isTrackFrozen(track->id));
    const auto* clip = project.findClip(selectedClipId);
    const auto* midiClip = project.findMidiClip(selectedClipId);

    if (track == nullptr)
    {
        updatingTrackName = true;
        inspectorName.setText("No selection", juce::dontSendNotification);
        updatingTrackName = false;
        inspectorName.setEditable(false, false, false);
        inspectorName.setTooltip({});
        inspectorDetails.setText({}, juce::dontSendNotification);
        volumeSlider.setEnabled(false);
        panSlider.setEnabled(false);
        muteButton.setEnabled(false);
        soloButton.setEnabled(false);
        armButton.setEnabled(false);
        trackColourButton.setEnabled(false);
        splitClipButton.setEnabled(false);
        deleteClipButton.setEnabled(false);
        trimClipStartButton.setEnabled(false);
        trimClipEndButton.setEnabled(false);
        inputSelector.setEnabled(false);
        stereoInputButton.setEnabled(false);
        monitorButton.setEnabled(false);
        outputSelector.setEnabled(false);
        refreshOutputControls();
        return;
    }

    const auto canRenameTrack = clip == nullptr
        && midiClip == nullptr
        && track->type != TrackType::master;
    updatingTrackName = true;
    inspectorName.setText(
        clip != nullptr
            ? clip->name
            : midiClip != nullptr
                ? midiClip->name
                : track->name,
        juce::dontSendNotification);
    updatingTrackName = false;
    inspectorName.setEditable(false, canRenameTrack, false);
    inspectorName.setTooltip(canRenameTrack
                                 ? "Double-click to rename this track"
                                 : juce::String());
    auto details = clip != nullptr
        ? juce::String(clip->durationSeconds, 2)
            + " s  |  "
            + clip->sourceFile.getFileName()
        : midiClip != nullptr
            ? juce::String(midiClip->durationBeats, 2)
                + " beats  |  "
                + juce::String(
                    static_cast<int>(midiClip->notes.size()))
                + " notes  |  "
                + (midiClip->editorMode == MidiEditorMode::drums
                       ? "DRUMS"
                       : "PIANO ROLL")
        : trackTypeToString(track->type).toUpperCase();
    if (clip == nullptr && midiClip == nullptr)
    {
        if (const auto* route = project.reampRouteForReturn(track->id))
        {
            const auto* source = project.findTrack(route->sourceTrackId);
            details << "  |  "
                    << (route->type == TonePathType::hardware
                            ? "REAMP RETURN"
                            : "PLUGIN TONE")
                    << " FROM "
                    << (source != nullptr ? source->name : juce::String("MISSING"));
        }
        const auto toneCount = static_cast<int>(std::count_if(
            project.reampRoutes.cbegin(),
            project.reampRoutes.cend(),
            [track](const auto& route)
            {
                return route.sourceTrackId == track->id;
            }));
        if (toneCount > 0)
            details << "  |  DI SOURCE " << juce::String(toneCount) << " PATHS";
    }
    inspectorDetails.setText(details, juce::dontSendNotification);
    if (track->frozenTrackId.isNotEmpty())
        inspectorDetails.setText(details + " | FROZEN: unfreeze to edit", juce::dontSendNotification);
    else if (track->freezeSourceTrackId.isNotEmpty())
        inspectorDetails.setText(details + " | FROZEN RENDER: use Unfreeze", juce::dontSendNotification);
    else if (!project.isTrackActive(track->id))
        inspectorDetails.setText(details + " | DEACTIVATED", juce::dontSendNotification);
    const auto frozen = project.isTrackFrozen(track->id);
    const auto mixEditable = project.isTrackMixEditable(track->id);
    insertPanel->setEnabled(!frozen && project.isTrackActive(track->id));
    routingPanel->setEnabled(!frozen);
    midiEditor.setEnabled(!frozen);
    const auto hasMixGain = track->type != TrackType::folder
        && track->type != TrackType::midi;
    const auto hasMixPan = track->type == TrackType::audio
        || track->type == TrackType::instrument
        || track->type == TrackType::aux
        || track->type == TrackType::bus
        || track->type == TrackType::controlRoom
        || track->type == TrackType::master;
    volumeSlider.setEnabled(hasMixGain && mixEditable);
    panSlider.setEnabled(hasMixPan && mixEditable);
    muteButton.setEnabled(
        hasMixGain && mixEditable
        && (track->type != TrackType::master || !track->muted));
    soloButton.setEnabled(track->type != TrackType::master && mixEditable);
    armButton.setEnabled(
        !frozen && (track->type == TrackType::audio
        || track->type == TrackType::instrument
        || track->type == TrackType::midi));
    trackColourButton.setEnabled(track->type != TrackType::master && mixEditable);
    splitClipButton.setEnabled(clip != nullptr && !frozen);
    deleteClipButton.setEnabled((clip != nullptr || midiClip != nullptr) && !frozen);
    trimClipStartButton.setEnabled(clip != nullptr && !frozen);
    trimClipEndButton.setEnabled(clip != nullptr && !frozen);
    inputSelector.setEnabled(track->type == TrackType::audio && !frozen);
    stereoInputButton.setEnabled(track->type == TrackType::audio && !frozen
                                 && track->inputChannel + 1 < inputSelector.getNumItems());
    monitorButton.setEnabled(track->type == TrackType::audio && !frozen);
    refreshOutputControls();
    if (frozen)
        outputSelector.setEnabled(false);
    volumeSlider.setValue(track->volumeDecibels, juce::dontSendNotification);
    panSlider.setValue(track->pan, juce::dontSendNotification);
    panSlider.setAccentColour(track->colour);
    muteButton.setColour(juce::TextButton::buttonColourId,
                         juce::Colour(track->muted ? StudioColours::amber : StudioColours::raised));
    muteButton.setAccessibleLabel(
        track->muted ? "Unmute track" : "Mute track");
    muteButton.setTooltip(
        track->muted
            ? "Unmute the selected track"
            : "Mute selected track");
    soloButton.setColour(juce::TextButton::buttonColourId,
                         juce::Colour(track->solo ? StudioColours::green : StudioColours::raised));
    soloButton.setAccessibleLabel(
        track->solo ? "Unsolo track" : "Solo track");
    soloButton.setTooltip(
        track->solo
            ? "Disable solo on the selected track"
            : "Solo selected track");
    armButton.setColour(juce::TextButton::buttonColourId,
                        juce::Colour(track->armed ? StudioColours::orange : StudioColours::raised));
    armButton.setAccessibleLabel(
        track->armed ? "Disarm track" : "Arm track");
    armButton.setTooltip(
        track->armed
            ? "Disarm the selected track"
            : "Arm audio tracks for recording or MIDI and instrument tracks for live input");
    const auto colourButtonBackground = track->type != TrackType::master
        ? track->colour
        : juce::Colour(StudioColours::raised);
    trackColourButton.setColour(juce::TextButton::buttonColourId,
                                colourButtonBackground);
    trackColourButton.setColour(juce::TextButton::textColourOffId,
                                colourButtonBackground.contrasting());
    stereoInputButton.setToggleState(track->stereoInput, juce::dontSendNotification);
    monitorButton.setToggleState(track->inputMonitoring, juce::dontSendNotification);
    monitorButton.setButtonText(track->inputMonitoring ? "MONITOR ON" : "MONITOR");
    updatingInputControls = true;
    inputSelector.setSelectedItemIndex(track->inputChannel, juce::dontSendNotification);
    updatingInputControls = false;
}

void MainComponent::refreshOutputControls()
{
    updatingOutputControls = true;
    outputSelector.clear(juce::dontSendNotification);
    outputTrackIds.clear();

    const auto* track = project.findTrack(selectedTrackId);
    if (track == nullptr)
    {
        outputSelector.addItem("No track selected", 1);
        outputSelector.setSelectedItemIndex(0, juce::dontSendNotification);
        outputSelector.setEnabled(false);
        updatingOutputControls = false;
        return;
    }
    if (track->type == TrackType::master)
    {
        outputSelector.addItem("Hardware output 1-2", 1);
        outputSelector.setSelectedItemIndex(0, juce::dontSendNotification);
        outputSelector.setEnabled(false);
        updatingOutputControls = false;
        return;
    }
    if (track->type == TrackType::controlRoom)
    {
        outputSelector.addItem(
            "Monitor hardware "
                + juce::String(track->hardwareOutputChannel + 1)
                + "-"
                + juce::String(track->hardwareOutputChannel + 2),
            1);
        outputSelector.setSelectedItemIndex(0, juce::dontSendNotification);
        outputSelector.setEnabled(false);
        updatingOutputControls = false;
        return;
    }
    if (track->type == TrackType::folder
        || track->type == TrackType::vca
        || track->type == TrackType::midi)
    {
        outputSelector.addItem("No audio output", 1);
        outputSelector.setSelectedItemIndex(0, juce::dontSendNotification);
        outputSelector.setEnabled(false);
        updatingOutputControls = false;
        return;
    }
    if (track->parentTrackId.isNotEmpty())
    {
        const auto* parent = project.findTrack(track->parentTrackId);
        outputSelector.addItem("Follows "
                                   + (parent != nullptr ? parent->name
                                                        : juce::String("parent")),
                               1);
        outputSelector.setSelectedItemIndex(0, juce::dontSendNotification);
        outputSelector.setEnabled(false);
        updatingOutputControls = false;
        return;
    }

    outputSelector.addItem("Master", 1);
    outputTrackIds.emplace_back();
    auto selectedIndex = 0;
    for (const auto& candidate : project.tracks)
    {
        if (candidate.type != TrackType::bus
            || candidate.parentTrackId.isNotEmpty()
            || candidate.id == track->id)
            continue;

        juce::String error;
        if (!project.validateTrackOutput(track->id, candidate.id, error))
            continue;
        outputSelector.addItem("Bus: " + candidate.name,
                               outputSelector.getNumItems() + 1);
        outputTrackIds.push_back(candidate.id);
        if (project.resolvedOutputTrackId(*track) == candidate.id)
            selectedIndex = static_cast<int>(outputTrackIds.size()) - 1;
    }

    outputSelector.setSelectedItemIndex(selectedIndex,
                                        juce::dontSendNotification);
    outputSelector.setEnabled(true);
    updatingOutputControls = false;
}

juce::Result MainComponent::ensureInputChannelsActive(
    int firstChannel, int channelCount)
{
    auto* device = currentAudioDevice();
    if (device == nullptr || deviceManager == nullptr)
        return juce::Result::fail("No audio device is open. Open Settings to select one.");
    const auto active = device->getActiveInputChannels();
    auto allActive = true;
    for (auto channel = firstChannel; channel < firstChannel + channelCount; ++channel)
        allActive = allActive && channel >= 0 && active[channel];
    if (allActive)
        return juce::Result::ok();
    const auto result = deviceManager->enableInputChannels(firstChannel, channelCount);
    if (result.failed())
        return result;
    if (!preserveStartupAudioSetup)
        if (const auto saveResult = deviceManager->saveCurrentSetup(); saveResult.failed())
            logError("audio.settings", saveResult.getErrorMessage());
    setStatus("Enabled audio input " + juce::String(firstChannel + 1)
                  + (channelCount > 1 ? "-" + juce::String(firstChannel + channelCount) : juce::String())
                  + " on " + deviceManager->getCurrentAudioDevice()->getName() + ".");
    return result;
}

void MainComponent::ensureTrackInputsActive()
{
    if (currentAudioDevice() == nullptr || audioEngine.isRecording())
        return;
    const auto available = currentAudioDevice()->getInputChannelNames().size();
    for (const auto& track : project.tracks)
    {
        if (track.type != TrackType::audio
            || !(track.armed || track.inputMonitoring)
            || !project.isTrackActive(track.id)
            || track.inputChannel < 0
            || track.inputChannel >= available)
            continue;
        const auto channels = track.stereoInput && track.inputChannel + 1 < available ? 2 : 1;
        if (const auto result = ensureInputChannelsActive(track.inputChannel, channels);
            result.failed())
        {
            logError("audio.device", result.getErrorMessage());
            setStatus(result.getErrorMessage(), true);
            return;
        }
    }
}

void MainComponent::refreshInputControls()
{
    const auto selectedIndex = inputSelector.getSelectedItemIndex();
    updatingInputControls = true;
    inputSelector.clear(juce::dontSendNotification);
    juce::StringArray outputNames;

    if (auto* device = currentAudioDevice())
    {
        const auto names = device->getInputChannelNames();
        juce::AudioDeviceManager::AudioDeviceSetup audioSetup;
        deviceManager->getAudioDeviceSetup(audioSetup);
        const auto configuredInputName = audioSetup.inputDeviceName.trim();
        const auto deviceName = configuredInputName.isNotEmpty()
            ? configuredInputName
            : device->getName().trim();
        for (int index = 0; index < names.size(); ++index)
        {
            auto channelName = names[index].trim();
            if (channelName.isEmpty() || channelName.containsOnly("0123456789"))
                channelName = "Input " + juce::String(index + 1);

            const auto displayName = deviceName.isNotEmpty()
                    && !channelName.containsIgnoreCase(deviceName)
                ? deviceName + " - " + channelName
                : channelName;
            inputSelector.addItem(displayName, index + 1);
        }
        outputNames = device->getOutputChannelNames();
        for (int index = 0; index < outputNames.size(); ++index)
        {
            outputNames.set(
                index,
                outputNames[index].trim().isNotEmpty()
                    ? outputNames[index].trim()
                    : "Output " + juce::String(index + 1));
        }
    }
    routingPanel->setHardwareOutputs(std::move(outputNames));

    if (inputSelector.getNumItems() == 0)
        inputSelector.addItem("No active input - open Settings", 1);

    const auto* track = project.findTrack(selectedTrackId);
    const auto requested = track != nullptr ? track->inputChannel : selectedIndex;
    inputSelector.setSelectedItemIndex(juce::jlimit(0,
                                                   inputSelector.getNumItems() - 1,
                                                   requested),
                                       juce::dontSendNotification);
    updatingInputControls = false;
    updateInspector();
}

void MainComponent::showTrackInputMenu(
    const juce::String& trackId,
    juce::Rectangle<int> targetScreenArea)
{
    const auto* track = project.findTrack(trackId);
    if (track == nullptr || track->type != TrackType::audio)
        return;

    juce::PopupMenu menu;
    if (auto* device = currentAudioDevice())
    {
        const auto names = device->getInputChannelNames();
        juce::AudioDeviceManager::AudioDeviceSetup setup;
        deviceManager->getAudioDeviceSetup(setup);
        const auto deviceName =
            setup.inputDeviceName.trim().isNotEmpty()
            ? setup.inputDeviceName.trim()
            : device->getName().trim();
        for (int index = 0; index < names.size(); ++index)
        {
            auto channelName = names[index].trim();
            if (channelName.isEmpty()
                || channelName.containsOnly("0123456789"))
                channelName =
                    "Input " + juce::String(index + 1);
            const auto label =
                deviceName.isNotEmpty()
                    && !channelName.containsIgnoreCase(
                        deviceName)
                ? deviceName + " - " + channelName
                : channelName;
            menu.addItem(
                index + 1,
                label,
                true,
                track->inputChannel == index);
        }
    }
    if (menu.getNumItems() == 0)
    {
        menu.addItem(
            "No active audio inputs",
            false,
            false,
            [] {});
        menu.addItem(
            "Open Audio / MIDI Settings...",
            [this] { showSettings(); });
        menu.showMenuAsync(
            juce::PopupMenu::Options()
                .withTargetScreenArea(targetScreenArea));
        return;
    }

    menu.showMenuAsync(
        juce::PopupMenu::Options()
            .withTargetScreenArea(targetScreenArea),
        [safe = juce::Component::SafePointer<MainComponent>(this),
         trackId](int result)
        {
            if (safe == nullptr || result <= 0)
                return;
            const auto* current =
                safe->project.findTrack(trackId);
            if (current == nullptr
                || current->type != TrackType::audio)
                return;
            const auto before =
                TrackMixState::fromTrack(*current);
            auto after = before;
            after.inputChannel = result - 1;
            safe->perform(
                std::make_unique<SetTrackMixCommand>(
                    trackId,
                    before,
                    after));
        });
}

void MainComponent::showTrackColourMenu()
{
    const auto* track = project.findTrack(selectedTrackId);
    if (track == nullptr || track->type == TrackType::master)
        return;

    struct ColourChoice
    {
        const char* name;
        juce::Colour colour;
    };
    const std::array choices {
        ColourChoice { "Ember", juce::Colour(0xffdd5b3f) },
        ColourChoice { "Amber", juce::Colour(0xffd99a42) },
        ColourChoice { "Mint", juce::Colour(0xff78c6a3) },
        ColourChoice { "Steel", juce::Colour(0xff7da9d9) },
        ColourChoice { "Violet", juce::Colour(0xffb47ac4) },
        ColourChoice { "Rose", juce::Colour(0xffd9799b) },
        ColourChoice { "Cyan", juce::Colour(0xff67c7d4) },
        ColourChoice { "Slate", juce::Colour(0xff8f969c) }
    };

    juce::PopupMenu menu;
    for (const auto& choice : choices)
    {
        juce::PopupMenu::Item item(choice.name);
        item.colour = choice.colour;
        item.isTicked = track->colour == choice.colour;
        item.action = [this, trackId = track->id, colour = choice.colour]
        {
            const auto* current = project.findTrack(trackId);
            if (current == nullptr || current->colour == colour)
                return;

            const auto before = TrackMixState::fromTrack(*current);
            auto after = before;
            after.colour = colour;
            perform(std::make_unique<SetTrackMixCommand>(trackId, before, after));
        };
        menu.addItem(std::move(item));
    }

    menu.addSeparator();
    juce::PopupMenu::Item customItem("Custom colour...");
    customItem.action = [safe = juce::Component::SafePointer<MainComponent>(this),
                         trackId = track->id,
                         initialColour = track->colour]
    {
        if (safe == nullptr)
            return;

        auto selector = std::make_unique<TrackColourSelector>(
            initialColour,
            [safe, trackId](juce::Colour previewColour)
            {
                if (safe == nullptr)
                    return;
                auto* previewTrack = safe->project.findTrack(trackId);
                if (previewTrack == nullptr)
                    return;

                previewTrack->colour = previewColour;
                safe->timeline.repaint();
                safe->mixer->repaint();
                if (safe->selectedTrackId == trackId)
                {
                    safe->trackColourButton.setColour(juce::TextButton::buttonColourId,
                                                      previewColour);
                    safe->trackColourButton.setColour(juce::TextButton::textColourOffId,
                                                      previewColour.contrasting());
                }
            },
            [safe, trackId](juce::Colour initial, juce::Colour selected)
            {
                if (safe == nullptr)
                    return;
                const auto* current = safe->project.findTrack(trackId);
                if (current == nullptr)
                    return;

                auto before = TrackMixState::fromTrack(*current);
                before.colour = initial;
                auto after = before;
                after.colour = selected;
                safe->perform(std::make_unique<SetTrackMixCommand>(trackId, before, after));
            });
        juce::CallOutBox::launchAsynchronously(std::move(selector),
                                               safe->trackColourButton.getScreenBounds(),
                                               nullptr);
    };
    menu.addItem(std::move(customItem));

    menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(trackColourButton));
}

void MainComponent::showTrackQuickEditor(const juce::String& trackId,
                                         juce::Rectangle<int> targetScreenArea)
{
    const auto* track = project.findTrack(trackId);
    if (track == nullptr)
        return;

    auto editor = std::make_unique<TrackQuickEditor>(
        track->name,
        track->colour,
        [safe = juce::Component::SafePointer<MainComponent>(this),
         trackId](juce::String name, juce::Colour colour)
        {
            if (safe == nullptr)
                return;
            const auto* current = safe->project.findTrack(trackId);
            if (current == nullptr)
                return;

            std::vector<std::unique_ptr<ProjectCommand>> commands;
            if (name != current->name)
            {
                commands.push_back(std::make_unique<RenameTrackCommand>(
                    trackId,
                    std::move(name)));
            }
            if (colour != current->colour)
            {
                const auto before = TrackMixState::fromTrack(*current);
                auto after = before;
                after.colour = colour;
                commands.push_back(std::make_unique<SetTrackMixCommand>(
                    trackId,
                    before,
                    after));
            }
            if (commands.empty())
                return;
            safe->perform(std::make_unique<BatchProjectCommand>(
                "Edit track appearance",
                std::move(commands)));
        });
    auto* editorPointer = editor.get();
    juce::CallOutBox::launchAsynchronously(std::move(editor),
                                           targetScreenArea,
                                           nullptr);
    juce::MessageManager::callAsync(
        [safe = juce::Component::SafePointer<TrackQuickEditor>(editorPointer)]
        {
            if (safe != nullptr)
                safe->focusName();
        });
}

void MainComponent::showLoopSettings()
{
    if (exportInProgress)
    {
        setStatus("Wait for the current export before editing the loop.", true);
        return;
    }
    if (hasActiveRecordingTargets() || audioEngine.isRecording() || recordingFinalizationInProgress)
    {
        showError("Loop settings unavailable", "Stop and finalize recording before changing loop boundaries.");
        return;
    }
    std::optional<juce::Range<double>> selection;
    if (const auto* clip = project.findClip(selectedClipId))
        selection = juce::Range<double>(clip->startSeconds, clip->endSeconds());
    else if (const auto* midi = project.findMidiClip(selectedClipId))
        selection = juce::Range<double>(
            project.secondsAtBeat(midi->startBeats), project.secondsAtBeat(midi->endBeats()));
    LoopSettingsComponent::show(
        project, audioEngine.currentSampleRate(), selection, *this,
        [safe = juce::Component::SafePointer<MainComponent>(this), projectId = project.id](
            const LoopRangeSettings& settings)
        {
            if (safe == nullptr)
                return;
            if (safe->project.id != projectId)
            {
                safe->showError("Loop settings unavailable", "The project changed while editing the loop.");
                return;
            }
            safe->applyLoopSettings(settings);
        });
}

bool MainComponent::applyLoopSettings(const LoopRangeSettings& settings)
{
    const auto changesBounds = !juce::exactlyEqual(settings.startSeconds, project.loopStartSeconds)
        || !juce::exactlyEqual(settings.endSeconds, project.loopEndSeconds);
    if (changesBounds
        && (hasActiveRecordingTargets() || audioEngine.isRecording() || recordingFinalizationInProgress))
    {
        loopButton.setToggleState(project.loopEnabled, juce::dontSendNotification);
        showError("Loop settings unavailable", "Stop and finalize recording before changing loop boundaries.");
        return false;
    }
    if (const auto result = TransportEditing::validateLoopRange(settings, audioEngine.currentSampleRate());
        result.failed())
    {
        loopButton.setToggleState(project.loopEnabled, juce::dontSendNotification);
        showError("Invalid loop range", result.getErrorMessage());
        return false;
    }
    if (!changesBounds && settings.enabled == project.loopEnabled)
        return true;
    const auto before = ProjectTransportState::fromProject(project);
    auto after = before;
    after.loopEnabled = settings.enabled;
    after.loopStartSeconds = settings.startSeconds;
    after.loopEndSeconds = settings.endSeconds;
    const auto applied = perform(std::make_unique<SetProjectTransportCommand>(before, after));
    loopButton.setToggleState(project.loopEnabled, juce::dontSendNotification);
    if (applied)
        setStatus("Loop " + juce::String(settings.startSeconds, 3) + " - "
                  + juce::String(settings.endSeconds, 3) + " s"
                  + (settings.enabled ? " enabled." : " saved; loop is off."));
    return applied;
}

void MainComponent::showSectionSettings(const juce::String& sectionId)
{
    if (exportInProgress)
    {
        setStatus("Wait for the current export before editing section settings.", true);
        return;
    }
    if (hasActiveRecordingTargets() || audioEngine.isRecording() || recordingFinalizationInProgress)
    {
        showError("Section settings unavailable", "Stop and finalize recording before editing section timing or click.");
        return;
    }
    if (project.findSection(sectionId) == nullptr)
    {
        showError("Section settings unavailable", "The selected section no longer exists.");
        return;
    }
    SectionSettingsComponent::show(
        project, sectionId, *this,
        [safe = juce::Component::SafePointer<MainComponent>(this),
         projectId = project.id, sectionId](SectionTransportSettings settings)
        {
            if (safe == nullptr)
                return;
            if (safe->project.id != projectId)
            {
                safe->showError("Section settings unavailable", "The project changed while editing section settings.");
                return;
            }
            if (safe->hasActiveRecordingTargets() || safe->audioEngine.isRecording()
                || safe->recordingFinalizationInProgress)
            {
                safe->showError("Section settings unavailable", "Stop and finalize recording before applying section settings.");
                return;
            }
            safe->perform(std::make_unique<SetSectionTransportCommand>(sectionId, std::move(settings)));
        });
}

void MainComponent::removeSongSection(const juce::String& sectionId)
{
    if (hasActiveRecordingTargets() || audioEngine.isRecording() || recordingFinalizationInProgress)
    {
        juce::String error;
        const auto settings = project.sectionTransportSettings(sectionId, error);
        if (settings && (settings->tempoBpm || settings->timeSignature || settings->clickSettings))
        {
            showError("Section removal unavailable", "Stop recording before removing section timing or click changes.");
            return;
        }
    }
    perform(std::make_unique<RemoveSongSectionCommand>(sectionId));
}

void MainComponent::setSongSectionRange(
    const juce::String& sectionId,
    double startSeconds,
    double endSeconds)
{
    const auto* section = project.findSection(sectionId);
    if (section == nullptr
        || !std::isfinite(startSeconds)
        || !std::isfinite(endSeconds)
        || startSeconds < 0.0
        || endSeconds <= startSeconds)
        return;
    if (hasActiveRecordingTargets()
        || audioEngine.isRecording()
        || recordingFinalizationInProgress)
    {
        juce::String error;
        const auto settings =
            project.sectionTransportSettings(
                sectionId,
                error);
        if (settings
            && (settings->tempoBpm
                || settings->timeSignature
                || settings->clickSettings))
        {
            showError(
                "Section edit unavailable",
                "Stop recording before moving or resizing a section with transport settings.");
            return;
        }
    }
    auto after = *section;
    after.timeSeconds = startSeconds;
    after.endTimeSeconds = endSeconds;
    perform(
        std::make_unique<SetSongSectionCommand>(
            *section,
            std::move(after)));
}

void MainComponent::showTrackingMenu()
{
    const auto position = audioEngine.positionSeconds();
    juce::PopupMenu menu;
    menu.addSectionHeader("Named markers");
    menu.addItem("Add marker at playhead...", [this, position]
    {
        promptProjectMarker(position);
    });
    juce::PopupMenu markers;
    for (const auto& marker : project.markers)
    {
        juce::PopupMenu actions;
        actions.addItem("Go to marker", [this, markerId = marker.id]
        {
            const auto found = std::find_if(
                project.markers.cbegin(), project.markers.cend(),
                [&markerId](const auto& candidate) { return candidate.id == markerId; });
            if (found != project.markers.cend() && timeline.onSeek)
                timeline.onSeek(found->timeSeconds);
        });
        actions.addItem("Rename / move marker...", [this, markerId = marker.id]
        {
            promptProjectMarker(0.0, markerId);
        });
        actions.addItem("Delete marker", [this, markerId = marker.id]
        {
            removeProjectMarker(markerId);
        });
        markers.addSubMenu(
            marker.name + " (" + juce::String(marker.timeSeconds, 3) + " s)",
            actions);
    }
    menu.addSubMenu("Edit or navigate markers", markers, !project.markers.empty());
    menu.addSeparator();
    menu.addSectionHeader("Song sections");
    menu.addItem("Add section at playhead...", [this, position]
    {
        promptSongSection(position);
    });
    juce::PopupMenu sections;
    for (const auto& section : project.sections)
    {
        juce::PopupMenu actions;
        actions.addItem("Tempo, time signature and click...", [this, sectionId = section.id]
        {
            showSectionSettings(sectionId);
        });
        actions.addItem("Go to section", [this, sectionId = section.id]
        {
            const auto* found = project.findSection(sectionId);
            if (found != nullptr && timeline.onSeek)
                timeline.onSeek(found->timeSeconds);
        });
        actions.addItem("Rename / move section...", [this, sectionId = section.id]
        {
            promptSongSection(0.0, sectionId);
        });
        actions.addItem("Delete section", [this, sectionId = section.id]
        {
            removeSongSection(sectionId);
        });
        sections.addSubMenu(
            section.name + " (" + juce::String(section.timeSeconds, 3) + " s)",
            actions);
    }
    menu.addSubMenu("Edit or navigate sections", sections, !project.sections.empty());
    menu.addSeparator();
    menu.addSectionHeader("Tempo and meter");
    menu.addItem("Add tempo change at playhead...", [this] { promptTempoChange(); });
    menu.addItem("Add meter change at playhead...", [this] { promptMeterChange(); });
    menu.addItem("Remove nearby tempo change", [this, position]
    {
        changeTransportState([this, position](auto& state)
        {
            const auto iterator = std::min_element(
                state.tempoChanges.begin(),
                state.tempoChanges.end(),
                [position](const auto& left, const auto& right)
                {
                    return std::abs(left.timeSeconds - position)
                        < std::abs(right.timeSeconds - position);
                });
            if (iterator == state.tempoChanges.end()
                || std::abs(iterator->timeSeconds - position) > 0.25)
            {
                setStatus("No tempo change is close to the playhead.", true);
                return;
            }
            state.tempoChanges.erase(iterator);
        });
    });
    menu.addItem("Remove nearby meter change", [this, position]
    {
        changeTransportState([this, position](auto& state)
        {
            const auto iterator = std::min_element(
                state.meterChanges.begin(),
                state.meterChanges.end(),
                [position](const auto& left, const auto& right)
                {
                    return std::abs(left.timeSeconds - position)
                        < std::abs(right.timeSeconds - position);
                });
            if (iterator == state.meterChanges.end()
                || std::abs(iterator->timeSeconds - position) > 0.25)
            {
                setStatus("No meter change is close to the playhead.", true);
                return;
            }
            state.meterChanges.erase(iterator);
        });
    });

    menu.addSeparator();
    menu.addSectionHeader("Punch and ranges");
    menu.addItem("Configure loop range...", [this] { showLoopSettings(); });
    menu.addItem("Punch recording",
                 true,
                 project.punchEnabled,
                 [this]
                 {
                     changeTransportState([](auto& state)
                     {
                         state.punchEnabled = !state.punchEnabled;
                     });
                 });
    menu.addItem("Set punch in to playhead", [this, position]
    {
        changeTransportState([position](auto& state)
        {
            state.punchInSeconds = position;
            state.punchOutSeconds = std::max(state.punchOutSeconds, position + 0.01);
        });
    });
    menu.addItem("Set punch out to playhead", [this, position]
    {
        changeTransportState([position](auto& state)
        {
            state.punchOutSeconds = position;
        });
    });
    menu.addItem("Set loop start to playhead", [this, position]
    {
        applyLoopSettings({
            project.loopEnabled, position, std::max(project.loopEndSeconds, position + 0.01)
        });
    });
    menu.addItem("Set loop end to playhead", [this, position]
    {
        applyLoopSettings({ project.loopEnabled, project.loopStartSeconds, position });
    });

    const auto addIntegerChoices = [this](const juce::String& title,
                                          int current,
                                          std::initializer_list<int> values,
                                          const std::function<void(ProjectTransportState&, int)>& set)
    {
        juce::PopupMenu submenu;
        for (const auto value : values)
        {
            submenu.addItem(juce::String(value),
                            true,
                            value == current,
                            [this, value, set]
                            {
                                changeTransportState([value, set](auto& state)
                                {
                                    set(state, value);
                                });
                            });
        }
        return std::pair { title, submenu };
    };

    auto countIn = addIntegerChoices(
        "Count-in bars",
        project.countInBars,
        { 0, 1, 2, 4, 8 },
        [](auto& state, int value) { state.countInBars = value; });
    menu.addSubMenu(countIn.first, countIn.second);
    auto subdivision = addIntegerChoices(
        "Click subdivision",
        project.metronomeSubdivision,
        { 1, 2, 3, 4, 6, 8 },
        [](auto& state, int value) { state.metronomeSubdivision = value; });
    menu.addSubMenu(subdivision.first, subdivision.second);

    const auto addRollChoices = [this](const juce::String& title,
                                       double current,
                                       const std::function<void(ProjectTransportState&, double)>& set)
    {
        juce::PopupMenu submenu;
        for (const auto value : { 0.0, 0.5, 1.0, 2.0, 4.0 })
        {
            submenu.addItem(juce::String(value, 1) + " s",
                            true,
                            std::abs(value - current) < 0.0001,
                            [this, value, set]
                            {
                                changeTransportState([value, set](auto& state)
                                {
                                    set(state, value);
                                });
                            });
        }
        return std::pair { title, submenu };
    };

    auto preRoll = addRollChoices(
        "Pre-roll",
        project.preRollSeconds,
        [](auto& state, double value) { state.preRollSeconds = value; });
    menu.addSubMenu(preRoll.first, preRoll.second);
    auto postRoll = addRollChoices(
        "Post-roll",
        project.postRollSeconds,
        [](auto& state, double value) { state.postRollSeconds = value; });
    menu.addSubMenu(postRoll.first, postRoll.second);

    const auto addLevelChoices = [this](
                                     const juce::String& title,
                                     float current,
                                     const std::function<void(
                                         ProjectTransportState&,
                                         float)>& set)
    {
        juce::PopupMenu submenu;
        for (const auto value : { 0.0f, 0.25f, 0.5f, 0.65f, 0.75f, 1.0f })
        {
            submenu.addItem(
                juce::String(static_cast<int>(std::round(value * 100.0f)))
                    + "%",
                true,
                std::abs(value - current) < 0.0001f,
                [this, value, set]
                {
                    changeTransportState([value, set](auto& state)
                    {
                        set(state, value);
                    });
                });
        }
        return std::pair { title, submenu };
    };

    auto clickLevel = addLevelChoices(
        "Click level",
        project.metronomeLevel,
        [](auto& state, float value) { state.metronomeLevel = value; });
    menu.addSubMenu(clickLevel.first, clickLevel.second);
    auto accentLevel = addLevelChoices(
        "Accent level",
        project.metronomeAccentLevel,
        [](auto& state, float value)
        {
            state.metronomeAccentLevel = value;
        });
    menu.addSubMenu(accentLevel.first, accentLevel.second);

    juce::PopupMenu clickOutputMenu;
    if (auto* device = currentAudioDevice())
    {
        const auto names = device->getOutputChannelNames();
        for (int index = 0; index < names.size(); ++index)
        {
            auto name = names[index].trim();
            if (name.isEmpty())
                name = "Output " + juce::String(index + 1);
            clickOutputMenu.addItem(name,
                                    true,
                                    project.metronomeOutputChannel == index,
                                    [this, index]
                                    {
                                        changeTransportState([index](auto& state)
                                        {
                                            state.metronomeOutputChannel = index;
                                        });
                                    });
        }
    }
    if (clickOutputMenu.getNumItems() == 0)
        clickOutputMenu.addItem("No audio outputs", false, false, [] {});
    menu.addSubMenu("Click output", clickOutputMenu);

    menu.addSeparator();
    menu.addSectionHeader("Linked performance editing");
    menu.addItem("Link armed parent tracks", [this]
    {
        const auto trackIds = project.armedAudioParentTrackIds();
        if (trackIds.size() < 2)
        {
            setStatus("Arm at least two parent tracks before linking them.", true);
            return;
        }

        changeEditGroups([trackIds](auto& groups)
        {
            for (auto& group : groups)
            {
                group.trackIds.erase(
                    std::remove_if(group.trackIds.begin(),
                                   group.trackIds.end(),
                                   [&trackIds](const auto& trackId)
                                   {
                                       return std::find(trackIds.cbegin(),
                                                        trackIds.cend(),
                                                        trackId)
                                           != trackIds.cend();
                                   }),
                    group.trackIds.end());
                if (std::find(group.trackIds.cbegin(),
                              group.trackIds.cend(),
                              group.timingReferenceTrackId)
                    == group.trackIds.cend()
                    && !group.trackIds.empty())
                    group.timingReferenceTrackId = group.trackIds.front();
            }
            groups.erase(std::remove_if(groups.begin(),
                                        groups.end(),
                                        [](const auto& group)
                                        {
                                            return group.trackIds.size() < 2;
                                        }),
                         groups.end());

            EditGroup group;
            group.name = "Edit group " + juce::String(static_cast<int>(groups.size() + 1));
            group.trackIds = trackIds;
            group.timingReferenceTrackId = trackIds.front();
            groups.push_back(std::move(group));
        });
    });

    const auto selectedRootId = project.rootTrackId(selectedTrackId);
    const auto* selectedGroup = project.editGroupForTrack(selectedRootId);
    if (selectedGroup != nullptr)
    {
        const auto groupId = selectedGroup->id;
        menu.addItem("Linked edits enabled",
                     true,
                     selectedGroup->enabled,
                     [this, groupId]
                     {
                         changeEditGroups([groupId](auto& groups)
                         {
                             const auto group = std::find_if(
                                 groups.begin(),
                                 groups.end(),
                                 [&groupId](const auto& candidate)
                                 {
                                     return candidate.id == groupId;
                                 });
                             if (group != groups.end())
                                 group->enabled = !group->enabled;
                         });
                     });
        menu.addItem("Use selected track as timing reference",
                     selectedGroup->timingReferenceTrackId != selectedRootId,
                     false,
                     [this, groupId, selectedRootId]
                     {
                         changeEditGroups([groupId, selectedRootId](auto& groups)
                         {
                             const auto group = std::find_if(
                                 groups.begin(),
                                 groups.end(),
                                 [&groupId](const auto& candidate)
                                 {
                                     return candidate.id == groupId;
                                 });
                             if (group != groups.end())
                                 group->timingReferenceTrackId = selectedRootId;
                         });
                     });

        juce::PopupMenu strengthMenu;
        for (const auto strength : { 0.25, 0.5, 0.75, 1.0 })
        {
            strengthMenu.addItem(juce::String(static_cast<int>(strength * 100.0)) + "%",
                                 true,
                                 std::abs(selectedGroup->quantizeStrength - strength) < 0.0001,
                                 [this, groupId, strength]
                                 {
                                     changeEditGroups([groupId, strength](auto& groups)
                                     {
                                         const auto group = std::find_if(
                                             groups.begin(),
                                             groups.end(),
                                             [&groupId](const auto& candidate)
                                             {
                                                 return candidate.id == groupId;
                                             });
                                         if (group != groups.end())
                                             group->quantizeStrength = strength;
                                     });
                                 });
        }
        menu.addSubMenu("Quantize strength", strengthMenu);
        menu.addItem("Quantize selected linked edit", [this]
        {
            quantizeSelectedGroup();
        });
        menu.addItem("Add protected anchor at playhead", [this, groupId, position]
        {
            changeEditGroups([groupId, position](auto& groups)
            {
                const auto group = std::find_if(
                    groups.begin(),
                    groups.end(),
                    [&groupId](const auto& candidate)
                    {
                        return candidate.id == groupId;
                    });
                if (group == groups.end())
                    return;
                group->protectedAnchorsSeconds.push_back(position);
                std::sort(group->protectedAnchorsSeconds.begin(),
                          group->protectedAnchorsSeconds.end());
                group->protectedAnchorsSeconds.erase(
                    std::unique(group->protectedAnchorsSeconds.begin(),
                                group->protectedAnchorsSeconds.end(),
                                [](double left, double right)
                                {
                                    return std::abs(left - right) < 0.0001;
                                }),
                    group->protectedAnchorsSeconds.end());
            });
        });
        menu.addItem("Remove nearby protected anchor", [this, groupId, position]
        {
            changeEditGroups([groupId, position](auto& groups)
            {
                const auto group = std::find_if(
                    groups.begin(),
                    groups.end(),
                    [&groupId](const auto& candidate)
                    {
                        return candidate.id == groupId;
                    });
                if (group == groups.end() || group->protectedAnchorsSeconds.empty())
                    return;
                const auto anchor = std::min_element(
                    group->protectedAnchorsSeconds.begin(),
                    group->protectedAnchorsSeconds.end(),
                    [position](double left, double right)
                    {
                        return std::abs(left - position) < std::abs(right - position);
                    });
                if (std::abs(*anchor - position) <= 0.25)
                    group->protectedAnchorsSeconds.erase(anchor);
            });
        });
        menu.addItem("Unlink selected track", [this, groupId, selectedRootId]
        {
            changeEditGroups([groupId, selectedRootId](auto& groups)
            {
                const auto group = std::find_if(
                    groups.begin(),
                    groups.end(),
                    [&groupId](const auto& candidate)
                    {
                        return candidate.id == groupId;
                    });
                if (group == groups.end())
                    return;
                group->trackIds.erase(std::remove(group->trackIds.begin(),
                                                  group->trackIds.end(),
                                                  selectedRootId),
                                      group->trackIds.end());
                if (!group->trackIds.empty()
                    && group->timingReferenceTrackId == selectedRootId)
                    group->timingReferenceTrackId = group->trackIds.front();
                if (group->trackIds.size() < 2)
                    groups.erase(group);
            });
        });
    }

    menu.addSeparator();
    menu.addSectionHeader("DI and reamp tone paths");
    const auto* selectedRoot = project.findTrack(selectedRootId);
    if (selectedRoot != nullptr && selectedRoot->type == TrackType::audio)
    {
        juce::PopupMenu hardwareReturns;
        for (const auto& candidate : project.tracks)
        {
            if (candidate.parentTrackId.isNotEmpty()
                || candidate.type != TrackType::audio
                || candidate.id == selectedRootId)
                continue;
            const auto returnInUse = project.reampRouteForReturn(candidate.id)
                != nullptr;
            hardwareReturns.addItem(
                candidate.name,
                !returnInUse,
                false,
                [this, sourceTrackId = selectedRootId, returnTrackId = candidate.id]
                {
                    const auto* source = project.findTrack(sourceTrackId);
                    const auto* returnTrack = project.findTrack(returnTrackId);
                    if (source == nullptr || returnTrack == nullptr)
                        return;
                    changeReampRoutes([source, returnTrack](auto& routes)
                    {
                        ReampRoute route;
                        route.name = source->name + " -> " + returnTrack->name;
                        route.type = TonePathType::hardware;
                        route.sourceTrackId = source->id;
                        route.returnTrackId = returnTrack->id;
                        route.inputChannel = returnTrack->inputChannel;
                        routes.push_back(std::move(route));
                    });
                });
        }
        if (hardwareReturns.getNumItems() == 0)
            hardwareReturns.addItem("No available return tracks", false, false, [] {});
        menu.addSubMenu("Create hardware path to", hardwareReturns);
        menu.addItem("Create plugin tone path", [this, sourceTrackId = selectedRootId]
        {
            createPluginTonePath(sourceTrackId);
        });
    }

    const auto route = std::find_if(
        project.reampRoutes.cbegin(),
        project.reampRoutes.cend(),
        [&selectedRootId](const auto& candidate)
        {
            return candidate.sourceTrackId == selectedRootId
                || candidate.returnTrackId == selectedRootId;
        });
    if (route != project.reampRoutes.cend())
    {
        const auto routeId = route->id;
        menu.addItem("Tone path enabled",
                     true,
                     route->enabled,
                     [this, routeId]
                     {
                         changeReampRoutes([routeId](auto& routes)
                         {
                             const auto current = std::find_if(
                                 routes.begin(),
                                 routes.end(),
                                 [&routeId](const auto& candidate)
                                 {
                                     return candidate.id == routeId;
                                 });
                             if (current != routes.end())
                                 current->enabled = !current->enabled;
                         });
                     });
        menu.addItem("Invert return polarity",
                     true,
                     route->polarityInverted,
                     [this, routeId]
                     {
                         changeReampRoutes([routeId](auto& routes)
                         {
                             const auto current = std::find_if(
                                 routes.begin(),
                                 routes.end(),
                                 [&routeId](const auto& candidate)
                                 {
                                     return candidate.id == routeId;
                                 });
                             if (current != routes.end())
                                 current->polarityInverted
                                     = !current->polarityInverted;
                         });
                     });

        juce::PopupMenu alignmentMenu;
        for (const auto adjustment : { -128, -32, -1, 0, 1, 32, 128 })
        {
            alignmentMenu.addItem(
                (adjustment > 0 ? "+" : "") + juce::String(adjustment) + " samples",
                true,
                route->alignmentOffsetSamples == adjustment,
                [this, routeId, adjustment]
                {
                    changeReampRoutes([routeId, adjustment](auto& routes)
                    {
                        const auto current = std::find_if(
                            routes.begin(),
                            routes.end(),
                            [&routeId](const auto& candidate)
                            {
                                return candidate.id == routeId;
                            });
                        if (current != routes.end())
                            current->alignmentOffsetSamples = adjustment;
                    });
                });
        }
        menu.addSubMenu("Fine alignment", alignmentMenu);

        if (route->type == TonePathType::hardware)
        {
            juce::PopupMenu outputMenu;
            juce::PopupMenu inputMenu;
            if (auto* device = currentAudioDevice())
            {
                const auto outputs = device->getOutputChannelNames();
                for (int index = 0; index < outputs.size(); ++index)
                {
                    auto name = outputs[index].trim();
                    if (name.isEmpty())
                        name = "Output " + juce::String(index + 1);
                    outputMenu.addItem(name,
                                       true,
                                       route->outputChannel == index,
                                       [this, routeId, index]
                                       {
                                           changeReampRoutes([routeId, index](auto& routes)
                                           {
                                               const auto current = std::find_if(
                                                   routes.begin(),
                                                   routes.end(),
                                                   [&routeId](const auto& candidate)
                                                   {
                                                       return candidate.id == routeId;
                                                   });
                                               if (current != routes.end())
                                                   current->outputChannel = index;
                                           });
                                       });
                }
                const auto inputs = device->getInputChannelNames();
                for (int index = 0; index < inputs.size(); ++index)
                {
                    auto name = inputs[index].trim();
                    if (name.isEmpty())
                        name = "Input " + juce::String(index + 1);
                    inputMenu.addItem(name,
                                      true,
                                      route->inputChannel == index,
                                      [this, routeId, index]
                                      {
                                          changeReampRoutes([routeId, index](auto& routes)
                                          {
                                              const auto current = std::find_if(
                                                  routes.begin(),
                                                  routes.end(),
                                                  [&routeId](const auto& candidate)
                                                  {
                                                      return candidate.id == routeId;
                                                  });
                                              if (current != routes.end())
                                                  current->inputChannel = index;
                                          });
                                      });
                }
            }
            menu.addSubMenu("Reamp output", outputMenu);
            menu.addSubMenu("Return input", inputMenu);
            menu.addItem("Calibrate round-trip latency", [this, routeId]
            {
                const auto current = std::find_if(
                    project.reampRoutes.cbegin(),
                    project.reampRoutes.cend(),
                    [&routeId](const auto& candidate)
                    {
                        return candidate.id == routeId;
                    });
                if (current == project.reampRoutes.cend())
                    return;
                const auto result = audioEngine.startLatencyCalibration(
                    current->outputChannel,
                    current->inputChannel);
                if (result.failed())
                {
                    showError("Reamp calibration unavailable",
                              result.getErrorMessage());
                    return;
                }
                calibratingReampRouteId = routeId;
                setStatus("Sending reamp calibration pulse...");
            });
        }
        menu.addSeparator();
        menu.addItem("Capture tone snapshot",
                     [this, routeId]
                     {
                         captureToneSnapshot(routeId);
                     });
        juce::PopupMenu snapshotMenu;
        std::vector<const ToneSnapshot*> routeSnapshots;
        for (const auto& snapshot : project.toneSnapshots)
        {
            if (snapshot.reampRouteId != routeId)
                continue;
            routeSnapshots.push_back(&snapshot);
            auto label = snapshot.name;
            const auto stale =
                ReampSnapshotService::staleReason(project, snapshot);
            if (stale.isNotEmpty())
                label << " [STALE: " << stale << "]";
            if (snapshot.id == route->activeSnapshotId)
                label << " [ACTIVE]";
            snapshotMenu.addItem(
                label,
                [this, snapshotId = snapshot.id]
                {
                    recallToneSnapshot(snapshotId);
                });
        }
        if (routeSnapshots.empty())
            snapshotMenu.addItem("No snapshots", false, false, [] {});
        menu.addSubMenu("Recall tone snapshot", snapshotMenu);
        if (!routeSnapshots.empty() && route->type == TonePathType::plugin)
        {
            const auto* active = std::find_if(
                                     routeSnapshots.cbegin(),
                                     routeSnapshots.cend(),
                                     [route](const auto* snapshot)
                                     {
                                         return snapshot->id
                                             == route->activeSnapshotId;
                                     })
                    != routeSnapshots.cend()
                ? *std::find_if(
                      routeSnapshots.cbegin(),
                      routeSnapshots.cend(),
                      [route](const auto* snapshot)
                      {
                          return snapshot->id == route->activeSnapshotId;
                      })
                : routeSnapshots.back();
            menu.addItem("Freeze active tone",
                         [this, routeId]
                         {
                             renderToneSnapshots(routeId, false, true, false);
                         });
            menu.addItem("Print active tone",
                         [this, routeId]
                         {
                             renderToneSnapshots(routeId, false, false, true);
                         });
            menu.addItem("Batch render all tones",
                         [this, routeId]
                         {
                             renderToneSnapshots(routeId, true, false, false);
                         });
            if (active != nullptr && active->frozen)
            {
                menu.addItem("Unfreeze active tone",
                             [this, snapshotId = active->id]
                             {
                                 unfreezeToneSnapshot(snapshotId);
                             });
            }
        }
        menu.addItem("Remove tone path", [this, routeId]
        {
            changeReampRoutes([routeId](auto& routes)
            {
                routes.erase(std::remove_if(routes.begin(),
                                            routes.end(),
                                            [&routeId](const auto& candidate)
                                            {
                                                return candidate.id == routeId;
                                            }),
                             routes.end());
            });
        });
    }

    menu.addSeparator();
    menu.addSectionHeader("Mixer snapshots");
    menu.addItem("Capture selected track snapshot",
                 [this] { captureMixerSnapshot(); });
    juce::PopupMenu mixerSnapshots;
    for (const auto& snapshot : project.mixerSnapshots)
        mixerSnapshots.addItem(
            snapshot.name,
            [this, snapshotId = snapshot.id]
            {
                recallMixerSnapshot(snapshotId);
            });
    if (project.mixerSnapshots.empty())
        mixerSnapshots.addItem("No mixer snapshots", false, false, [] {});
    menu.addSubMenu("Recall mixer snapshot", mixerSnapshots);
    menu.addSeparator();
    menu.addItem("Check installed VST3 plug-ins",
                 [this] { checkInstalledVstPlugins(); });

    menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(trackingButton));
}

void MainComponent::promptProjectMarker(
    double position,
    const juce::String& markerId)
{
    std::optional<ProjectMarker> before;
    if (markerId.isNotEmpty())
    {
        const auto* marker = project.findMarker(markerId);
        if (marker == nullptr)
        {
            showError(
                "Marker unavailable",
                "The selected marker no longer exists.");
            return;
        }
        before = *marker;
        position = marker->timeSeconds;
    }
    auto* dialog = new juce::AlertWindow(
        before.has_value() ? "Edit named marker" : "Add named marker",
        "Markers are draggable timeline flags used for labels, navigation, and export ranges.",
        juce::MessageBoxIconType::NoIcon);
    dialog->addTextEditor(
        "name",
        before.has_value()
            ? before->name
            : "Marker "
                + juce::String(
                    static_cast<int>(
                        project.markers.size() + 1)),
        "Name");
    dialog->addTextEditor(
        "position",
        juce::String(position, 9),
        "Position (seconds)");
    dialog->addButton(
        before.has_value() ? "Save" : "Create",
        1,
        juce::KeyPress(juce::KeyPress::returnKey));
    dialog->addButton(
        "Cancel",
        0,
        juce::KeyPress(juce::KeyPress::escapeKey));
    dialog->centreAroundComponent(&trackingButton, 500, 250);
    const juce::Component::SafePointer<juce::AlertWindow>
        dialogSafe(dialog);
    dialog->enterModalState(
        true,
        juce::ModalCallbackFunction::create(
            [safe = juce::Component::SafePointer<MainComponent>(
                 this),
             dialogSafe,
             before](int result)
            {
                if (result != 1
                    || safe == nullptr
                    || dialogSafe == nullptr)
                    return;

                auto marker =
                    before.value_or(ProjectMarker {});
                marker.name =
                    dialogSafe->getTextEditorContents("name")
                        .trim();
                const auto parsedPosition =
                    parseFiniteNumber(
                        dialogSafe
                            ->getTextEditorContents("position")
                            .trim());
                if (marker.name.isEmpty()
                    || !parsedPosition.has_value()
                    || *parsedPosition < 0.0)
                {
                    safe->showError(
                        "Marker unavailable",
                        "Enter a name and a finite, non-negative position in seconds.");
                    return;
                }
                marker.timeSeconds = *parsedPosition;
                if (before.has_value())
                {
                    safe->perform(
                        std::make_unique<
                            SetProjectMarkerCommand>(
                            *before,
                            std::move(marker)));
                }
                else
                {
                    safe->perform(
                        std::make_unique<
                            AddProjectMarkerCommand>(
                            std::move(marker)));
                }
            }),
        true);
}

void MainComponent::moveProjectMarker(
    const juce::String& markerId,
    double position)
{
    const auto* marker = project.findMarker(markerId);
    if (marker == nullptr
        || !std::isfinite(position)
        || position < 0.0)
        return;
    auto moved = *marker;
    moved.timeSeconds = position;
    perform(std::make_unique<SetProjectMarkerCommand>(
        *marker,
        std::move(moved)));
}

void MainComponent::removeProjectMarker(
    const juce::String& markerId)
{
    perform(
        std::make_unique<RemoveProjectMarkerCommand>(
            markerId));
}

void MainComponent::promptSongSection(double position,
                                      const juce::String& sectionId)
{
    std::optional<SongSection> before;
    if (sectionId.isNotEmpty())
    {
        const auto found = std::find_if(
            project.sections.cbegin(), project.sections.cend(),
            [&sectionId](const auto& section) { return section.id == sectionId; });
        if (found == project.sections.cend())
        {
            showError("Section unavailable", "The selected section no longer exists.");
            return;
        }
        before = *found;
        position = before->timeSeconds;
    }
    auto* dialog = new juce::AlertWindow(
        before.has_value() ? "Edit song section" : "Add song section",
        "Sections define named song ranges and can own tempo, meter, and click settings.",
        juce::MessageBoxIconType::NoIcon);
    dialog->addTextEditor(
        "name",
        before.has_value()
            ? before->name
            : "Section " + juce::String(static_cast<int>(project.sections.size() + 1)),
        "Name");
    dialog->addTextEditor("position", juce::String(position, 9), "Position (seconds)");
    dialog->addTextEditor(
        "end",
        before.has_value()
                && before->endTimeSeconds.has_value()
            ? juce::String(*before->endTimeSeconds, 9)
            : juce::String(),
        "End (seconds, optional)");
    dialog->addButton(before.has_value() ? "Save" : "Create",
                      1, juce::KeyPress(juce::KeyPress::returnKey));
    dialog->addButton(before.has_value() ? "Save + timing" : "Create + timing", 2);
    dialog->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
    dialog->centreAroundComponent(&trackingButton, 500, 310);
    const juce::Component::SafePointer<juce::AlertWindow> dialogSafe(dialog);
    dialog->enterModalState(
        true,
        juce::ModalCallbackFunction::create(
            [safe = juce::Component::SafePointer<MainComponent>(this),
             dialogSafe,
             before](int result)
            {
                if ((result != 1 && result != 2) || safe == nullptr || dialogSafe == nullptr)
                    return;

                auto section = before.value_or(SongSection {});
                section.name = dialogSafe->getTextEditorContents("name").trim();
                const auto parsedPosition = parseFiniteNumber(
                    dialogSafe->getTextEditorContents("position"));
                const auto endText =
                    dialogSafe
                        ->getTextEditorContents("end")
                        .trim();
                section.endTimeSeconds.reset();
                auto validEnd = true;
                if (endText.isNotEmpty())
                {
                    const auto endSeconds =
                        parseFiniteNumber(endText);
                    validEnd =
                        parsedPosition.has_value()
                        && endSeconds.has_value()
                        && *endSeconds > *parsedPosition;
                    if (validEnd)
                        section.endTimeSeconds =
                            *endSeconds;
                }
                if (section.name.isEmpty()
                    || !parsedPosition.has_value()
                    || *parsedPosition < 0.0
                    || !validEnd)
                {
                    safe->showError("Section unavailable",
                                    "Enter a name, a finite non-negative start, and an optional end after the start.");
                    return;
                }
                section.timeSeconds = *parsedPosition;
                if (before && !juce::exactlyEqual(before->timeSeconds, section.timeSeconds)
                    && (safe->hasActiveRecordingTargets() || safe->audioEngine.isRecording()
                        || safe->recordingFinalizationInProgress))
                {
                    juce::String error;
                    const auto settings = safe->project.sectionTransportSettings(before->id, error);
                    if (settings && (settings->tempoBpm || settings->timeSignature || settings->clickSettings))
                    {
                        safe->showError("Section move unavailable",
                                        "Stop recording before moving section timing or click changes.");
                        return;
                    }
                }
                const auto id = section.id;
                const auto applied = before.has_value()
                    ? safe->perform(std::make_unique<SetSongSectionCommand>(*before, std::move(section)))
                    : safe->perform(std::make_unique<AddSongSectionCommand>(std::move(section)));
                if (applied && result == 2)
                    juce::MessageManager::callAsync([safe, id]
                    {
                        if (safe != nullptr)
                            safe->showSectionSettings(id);
                    });
            }),
        true);
}

void MainComponent::showAutomationPanel()
{
    auto panel = std::make_unique<AutomationPanel>(audioEngine.currentSampleRate());
    auto* panelPointer = panel.get();
    panel->setProject(&project);
    panel->setTrack(selectedTrackId);
    panel->setPositionSeconds(audioEngine.positionSeconds());
    panel->setRuntimeStatuses(audioEngine.pluginRuntimeStatuses());
    const juce::Component::SafePointer<MainComponent> safe(this);
    const juce::Component::SafePointer<AutomationPanel> panelSafe(
        panelPointer);
    panel->onModeChanged = [safe, panelSafe](
                               const auto& trackId,
                               auto mode,
                               bool armed)
    {
        if (safe == nullptr)
            return;
        safe->perform(std::make_unique<SetTrackAutomationModeCommand>(
            trackId,
            mode,
            armed));
        if (panelSafe != nullptr)
            panelSafe->refresh();
    };
    panel->onAddLane = [safe, panelSafe](auto lane)
    {
        if (safe == nullptr)
            return;
        safe->perform(std::make_unique<AddAutomationLaneCommand>(
            std::move(lane)));
        if (panelSafe != nullptr)
            panelSafe->refresh();
    };
    panel->onUpdateLane = [safe](auto before, auto after)
    {
        if (safe == nullptr)
            return juce::Result::fail("The project is no longer available.");
        return safe->perform(std::make_unique<SetAutomationLaneCommand>(
            std::move(before), std::move(after)))
            ? juce::Result::ok()
            : juce::Result::fail("The automation edit was rejected. See the project error for details.");
    };
    panel->onRemoveLane = [safe, panelSafe](const auto& laneId)
    {
        if (safe == nullptr)
            return;
        safe->perform(std::make_unique<RemoveAutomationLaneCommand>(
            laneId));
        if (panelSafe != nullptr)
            panelSafe->refresh();
    };
    panel->onCommitPreview = [safe, panelSafe]
    {
        if (safe == nullptr)
            return;
        safe->commitAutomationPreview();
        if (panelSafe != nullptr)
            panelSafe->refresh();
    };
    juce::CallOutBox::launchAsynchronously(
        std::move(panel),
        automationButton.getScreenBounds(),
        nullptr);
}

void MainComponent::promptTempoChange()
{
    const auto position = audioEngine.positionSeconds();
    auto* dialog = new juce::AlertWindow("Tempo change",
                                         "Set the tempo at the current playhead.",
                                         juce::MessageBoxIconType::NoIcon);
    dialog->addTextEditor("bpm",
                          juce::String(project.tempoAt(position), 2),
                          "BPM");
    dialog->addComboBox("transition",
                        { "Jump", "Ramp from previous point" },
                        "Transition");
    dialog->getComboBoxComponent("transition")->setSelectedItemIndex(0);
    dialog->addButton("Apply", 1, juce::KeyPress(juce::KeyPress::returnKey));
    dialog->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
    dialog->centreAroundComponent(&trackingButton, 380, 210);
    const juce::Component::SafePointer<juce::AlertWindow> dialogSafe(dialog);
    dialog->enterModalState(
        true,
        juce::ModalCallbackFunction::create(
            [safe = juce::Component::SafePointer<MainComponent>(this),
             dialogSafe,
             position](int result)
            {
                if (result != 1 || safe == nullptr || dialogSafe == nullptr)
                    return;

                const auto bpm = dialogSafe->getTextEditorContents("bpm").getDoubleValue();
                if (bpm < 20.0 || bpm > 400.0)
                {
                    safe->showError("Tempo change unavailable",
                                    "Enter a tempo from 20 to 400 BPM.");
                    return;
                }
                const auto rampFromPrevious
                    = dialogSafe->getComboBoxComponent("transition")
                          ->getSelectedItemIndex()
                    == 1;
                safe->changeTransportState([position, bpm, rampFromPrevious](auto& state)
                {
                    if (state.tempoChanges.empty() && position > 0.0001)
                        state.tempoChanges.push_back({ 0.0, state.tempo, false });

                    const auto existing = std::find_if(
                        state.tempoChanges.begin(),
                        state.tempoChanges.end(),
                        [position](const auto& change)
                        {
                            return std::abs(change.timeSeconds - position) < 0.0001;
                        });
                    if (existing != state.tempoChanges.end())
                        existing->bpm = bpm;
                    else
                        state.tempoChanges.push_back({ position, bpm, false });

                    std::stable_sort(state.tempoChanges.begin(),
                                     state.tempoChanges.end(),
                                     [](const auto& left, const auto& right)
                                     {
                                         return left.timeSeconds < right.timeSeconds;
                                     });
                    const auto inserted = std::find_if(
                        state.tempoChanges.begin(),
                        state.tempoChanges.end(),
                        [position](const auto& change)
                        {
                            return std::abs(change.timeSeconds - position) < 0.0001;
                        });
                    if (inserted != state.tempoChanges.begin()
                        && inserted != state.tempoChanges.end())
                        (inserted - 1)->rampToNext = rampFromPrevious;
                    if (position <= 0.0001)
                        state.tempo = bpm;
                });
            }),
        true);
}

void MainComponent::promptMeterChange()
{
    const auto position = audioEngine.positionSeconds();
    const auto current = project.meterAt(position);
    auto* dialog = new juce::AlertWindow("Meter change",
                                         "Set the time signature at the current playhead.",
                                         juce::MessageBoxIconType::NoIcon);
    dialog->addTextEditor("numerator",
                          juce::String(current.numerator),
                          "Numerator");
    dialog->addComboBox("denominator",
                        { "1", "2", "4", "8", "16", "32" },
                        "Denominator");
    const std::array denominators { 1, 2, 4, 8, 16, 32 };
    const auto denominator = std::find(denominators.cbegin(),
                                       denominators.cend(),
                                       current.denominator);
    dialog->getComboBoxComponent("denominator")->setSelectedItemIndex(
        denominator == denominators.cend()
            ? 2
            : static_cast<int>(std::distance(denominators.cbegin(), denominator)));
    dialog->addButton("Apply", 1, juce::KeyPress(juce::KeyPress::returnKey));
    dialog->addButton("Cancel", 0, juce::KeyPress(juce::KeyPress::escapeKey));
    dialog->centreAroundComponent(&trackingButton, 380, 210);
    const juce::Component::SafePointer<juce::AlertWindow> dialogSafe(dialog);
    dialog->enterModalState(
        true,
        juce::ModalCallbackFunction::create(
            [safe = juce::Component::SafePointer<MainComponent>(this),
             dialogSafe,
             position,
             denominators](int result)
            {
                if (result != 1 || safe == nullptr || dialogSafe == nullptr)
                    return;

                const auto numerator
                    = dialogSafe->getTextEditorContents("numerator").getIntValue();
                const auto denominatorIndex
                    = dialogSafe->getComboBoxComponent("denominator")
                          ->getSelectedItemIndex();
                if (numerator < 1
                    || numerator > 32
                    || denominatorIndex < 0
                    || denominatorIndex >= static_cast<int>(denominators.size()))
                {
                    safe->showError("Meter change unavailable",
                                    "Enter a numerator from 1 to 32.");
                    return;
                }
                const auto selectedDenominator
                    = denominators[static_cast<std::size_t>(denominatorIndex)];
                safe->changeTransportState(
                    [position, numerator, selectedDenominator](auto& state)
                    {
                        if (state.meterChanges.empty() && position > 0.0001)
                        {
                            state.meterChanges.push_back({
                                0.0,
                                state.timeSignatureNumerator,
                                state.timeSignatureDenominator
                            });
                        }

                        const auto existing = std::find_if(
                            state.meterChanges.begin(),
                            state.meterChanges.end(),
                            [position](const auto& change)
                            {
                                return std::abs(change.timeSeconds - position) < 0.0001;
                            });
                        if (existing != state.meterChanges.end())
                        {
                            existing->numerator = numerator;
                            existing->denominator = selectedDenominator;
                        }
                        else
                        {
                            state.meterChanges.push_back({
                                position,
                                numerator,
                                selectedDenominator
                            });
                        }
                        std::stable_sort(state.meterChanges.begin(),
                                         state.meterChanges.end(),
                                         [](const auto& left, const auto& right)
                                         {
                                             return left.timeSeconds < right.timeSeconds;
                                         });
                        if (position <= 0.0001)
                        {
                            state.timeSignatureNumerator = numerator;
                            state.timeSignatureDenominator = selectedDenominator;
                        }
                    });
            }),
        true);
}

void MainComponent::createPluginTonePath(const juce::String& sourceTrackId)
{
    const auto* source = project.findTrack(sourceTrackId);
    if (source == nullptr
        || source->type != TrackType::audio
        || source->parentTrackId.isNotEmpty())
        return;

    const auto hasSourceAudio = std::any_of(
        project.tracks.cbegin(),
        project.tracks.cend(),
        [sourceTrackId](const auto& track)
        {
            return (track.id == sourceTrackId
                    || track.parentTrackId == sourceTrackId)
                && !track.clips.empty();
        });
    if (!hasSourceAudio)
    {
        setStatus("The DI source needs audio before creating a plugin tone path.", true);
        return;
    }

    Track toneTrack;
    toneTrack.name = source->name + " Tone";
    toneTrack.type = TrackType::audio;
    toneTrack.colour = source->colour.brighter(0.15f);

    ReampRoute route;
    route.name = toneTrack.name;
    route.type = TonePathType::plugin;
    route.sourceTrackId = sourceTrackId;
    route.returnTrackId = toneTrack.id;
    route.ownsReturnTrack = true;
    auto routes = project.reampRoutes;
    routes.push_back(route);

    const auto toneTrackId = toneTrack.id;
    std::vector<std::unique_ptr<ProjectCommand>> commands;
    commands.push_back(std::make_unique<AddTrackCommand>(std::move(toneTrack)));
    commands.push_back(std::make_unique<SetReampRoutesCommand>(project.reampRoutes,
                                                               std::move(routes)));
    if (perform(std::make_unique<BatchProjectCommand>(
            "Create plugin tone path",
            std::move(commands))))
    {
        selectTrack(toneTrackId);
        setStatus("Plugin tone path created. Add VST3 inserts to the new tone track.");
    }
}

void MainComponent::captureToneSnapshot(const juce::String& routeId)
{
    juce::String error;
    const auto route = std::find_if(
        project.reampRoutes.cbegin(),
        project.reampRoutes.cend(),
        [&routeId](const auto& candidate)
        {
            return candidate.id == routeId;
        });
    if (route == project.reampRoutes.cend()
        || !captureCurrentPluginStates(
            { route->returnTrackId },
            error))
    {
        showError("Tone snapshot failed",
                  error.isNotEmpty()
                      ? error
                      : juce::String("The reamp route no longer exists."));
        return;
    }
    const auto snapshot = ReampSnapshotService::capture(
        project,
        routeId,
        "Tone "
            + juce::String(
                static_cast<int>(project.toneSnapshots.size() + 1)),
        error);
    if (!snapshot.has_value())
    {
        showError("Tone snapshot failed", error);
        return;
    }
    if (perform(std::make_unique<AddToneSnapshotCommand>(*snapshot)))
        recallToneSnapshot(snapshot->id);
}

void MainComponent::recallToneSnapshot(const juce::String& snapshotId)
{
    const auto snapshot = std::find_if(
        project.toneSnapshots.cbegin(),
        project.toneSnapshots.cend(),
        [&snapshotId](const auto& candidate)
        {
            return candidate.id == snapshotId;
        });
    if (snapshot == project.toneSnapshots.cend())
    {
        setStatus("The tone snapshot no longer exists.", true);
        return;
    }
    if (perform(std::make_unique<RecallToneSnapshotCommand>(
            *snapshot,
            ToneSnapshotRecallMode::levelMatched)))
    {
        const auto stale =
            ReampSnapshotService::staleReason(project, *snapshot);
        setStatus(
            "Recalled "
                + snapshot->name
                + (std::abs(snapshot->comparisonGainDecibels) > 0.0001f
                       ? " (level match "
                           + juce::String(
                               snapshot->comparisonGainDecibels,
                               1)
                           + " dB)"
                       : juce::String())
                + (stale.isNotEmpty() ? " (stale: " + stale + ")"
                                      : juce::String()));
    }
}

void MainComponent::renderToneSnapshots(const juce::String& routeId,
                                        bool allSnapshots,
                                        bool freeze,
                                        bool print)
{
    if (!projectPackage.exists())
    {
        showError("Save required",
                  "Save the project before rendering tone snapshots.");
        return;
    }
    const auto route = std::find_if(
        project.reampRoutes.cbegin(),
        project.reampRoutes.cend(),
        [&routeId](const auto& candidate)
        {
            return candidate.id == routeId;
        });
    if (route == project.reampRoutes.cend()
        || route->type != TonePathType::plugin)
    {
        setStatus(
            "Plugin tone snapshots can render offline; hardware paths require a recorded return.",
            true);
        return;
    }

    std::vector<ToneSnapshot> snapshots;
    for (const auto& snapshot : project.toneSnapshots)
        if (snapshot.reampRouteId == routeId)
            snapshots.push_back(snapshot);
    if (snapshots.empty())
    {
        setStatus("Capture a tone snapshot before rendering.", true);
        return;
    }
    if (!allSnapshots)
    {
        const auto active = std::find_if(
            snapshots.cbegin(),
            snapshots.cend(),
            [route](const auto& snapshot)
            {
                return snapshot.id == route->activeSnapshotId;
            });
        const auto selected = active != snapshots.cend()
            ? *active
            : snapshots.back();
        snapshots = { selected };
    }
    if (exportInProgress)
    {
        setStatus("A render is already in progress.", true);
        return;
    }
    exportInProgress = true;
    stopTimer();
    exportInputBlocker.setVisible(true);
    exportInputBlocker.toFront(false);
    exportInputBlocker.grabKeyboardFocus();

    const auto outputDirectory =
        projectPackage.getChildFile("renders").getChildFile("tones");
    setStatus("Rendering "
              + juce::String(static_cast<int>(snapshots.size()))
              + (snapshots.size() == 1 ? " tone..." : " tones..."));
    auto reports = RenderEngine::batchToneSnapshots(
        audioEngine,
        project,
        snapshots,
        outputDirectory,
        [this](const auto& renderProject)
        {
            return pluginRuntimeRequests(renderProject);
        });
    exportInputBlocker.setVisible(false);
    startTimerHz(30);
    exportInProgress = false;
    auto updatedSnapshots = project.toneSnapshots;
    juce::File referenceFile;
    for (const auto& report : reports)
    {
        if (report.status != "success")
            continue;
        const auto snapshotId =
            report.scope.fromFirstOccurrenceOf("reamp:", false, false);
        const auto snapshot = std::find_if(
            updatedSnapshots.begin(),
            updatedSnapshots.end(),
            [&snapshotId](const auto& candidate)
            {
                return candidate.id == snapshotId;
            });
        if (snapshot == updatedSnapshots.end())
            continue;
        const juce::File output(report.outputFile);
        snapshot->renderFile = output.isAChildOf(projectPackage)
            ? output.getRelativePathFrom(projectPackage)
            : output.getFullPathName();
        snapshot->renderHash = report.outputHash;
        if (!allSnapshots)
            continue;
        if (!referenceFile.existsAsFile())
        {
            referenceFile = output;
            snapshot->comparisonGainDecibels = 0.0f;
        }
        else
        {
            juce::String matchError;
            if (const auto gain = RenderEngine::levelMatchGainDecibels(
                    referenceFile,
                    output,
                    matchError);
                gain.has_value())
                snapshot->comparisonGainDecibels = juce::jlimit(
                    -60.0f - snapshot->returnVolumeDecibels,
                    12.0f - snapshot->returnVolumeDecibels,
                    static_cast<float>(*gain));
        }
    }

    std::vector<std::unique_ptr<ProjectCommand>> commands;
    commands.push_back(std::make_unique<AddRenderReportsCommand>(reports));
    const auto success = std::find_if(
        reports.cbegin(),
        reports.cend(),
        [](const auto& report)
        {
            return report.status == "success";
        });
    if ((freeze || print) && success != reports.cend())
    {
        const auto snapshotId =
            success->scope.fromFirstOccurrenceOf("reamp:", false, false);
        const auto snapshot = std::find_if(
            updatedSnapshots.begin(),
            updatedSnapshots.end(),
            [&snapshotId](const auto& candidate)
            {
                return candidate.id == snapshotId;
            });
        const auto* returnTrack = snapshot != updatedSnapshots.end()
            ? project.findTrack(snapshot->returnTrackId)
            : nullptr;
        juce::String durationError;
        const auto duration = audioEngine.audioFileDuration(
            juce::File(success->outputFile),
            durationError);
        if (snapshot != updatedSnapshots.end()
            && returnTrack != nullptr
            && duration.has_value())
        {
            Track renderedTrack;
            renderedTrack.name = snapshot->name
                + (freeze ? " Freeze" : " Print");
            renderedTrack.type = TrackType::audio;
            renderedTrack.colour = returnTrack->colour.brighter(0.15f);
            renderedTrack.outputTrackId = returnTrack->outputTrackId;
            AudioClip clip;
            clip.name = renderedTrack.name;
            clip.sourceFile = juce::File(success->outputFile);
            clip.sourceHash =
                juce::SHA256(clip.sourceFile).toHexString();
            clip.durationSeconds = *duration;
            clip.sourceLengthSeconds = *duration;
            clip.sourceRangeEndSeconds = *duration;
            clip.colour = renderedTrack.colour;
            renderedTrack.clips.push_back(std::move(clip));
            const auto renderedTrackId = renderedTrack.id;
            commands.push_back(std::make_unique<AddTrackCommand>(
                std::move(renderedTrack)));
            if (freeze)
            {
                const auto before = TrackMixState::fromTrack(*returnTrack);
                auto after = before;
                after.muted = true;
                commands.push_back(std::make_unique<SetTrackMixCommand>(
                    returnTrack->id,
                    before,
                    after));
                snapshot->frozen = true;
                snapshot->frozenTrackId = renderedTrackId;
            }
        }
    }
    commands.push_back(std::make_unique<SetToneSnapshotsCommand>(
        project.toneSnapshots,
        std::move(updatedSnapshots)));
    if (perform(std::make_unique<BatchProjectCommand>(
            allSnapshots ? "Batch render tone snapshots"
                         : freeze ? "Freeze tone snapshot"
                                  : print ? "Print tone snapshot"
                                          : "Render tone snapshot",
            std::move(commands))))
    {
        const auto failures = static_cast<int>(std::count_if(
            reports.cbegin(),
            reports.cend(),
            [](const auto& report)
            {
                return report.status != "success";
            }));
        setStatus(
            "Rendered "
                + juce::String(
                    static_cast<int>(reports.size()) - failures)
                + " tone(s); "
                + juce::String(failures)
                + " failed.");
    }
}

void MainComponent::unfreezeToneSnapshot(const juce::String& snapshotId)
{
    const auto snapshot = std::find_if(
        project.toneSnapshots.cbegin(),
        project.toneSnapshots.cend(),
        [&snapshotId](const auto& candidate)
        {
            return candidate.id == snapshotId;
        });
    if (snapshot == project.toneSnapshots.cend()
        || !snapshot->frozen
        || snapshot->frozenTrackId.isEmpty())
        return;
    const auto* returnTrack = project.findTrack(snapshot->returnTrackId);
    if (returnTrack == nullptr)
        return;

    auto updated = project.toneSnapshots;
    const auto updatedSnapshot = std::find_if(
        updated.begin(),
        updated.end(),
        [&snapshotId](const auto& candidate)
        {
            return candidate.id == snapshotId;
        });
    updatedSnapshot->frozen = false;
    updatedSnapshot->frozenTrackId.clear();
    const auto before = TrackMixState::fromTrack(*returnTrack);
    auto after = before;
    after.muted = false;
    std::vector<std::unique_ptr<ProjectCommand>> commands;
    commands.push_back(std::make_unique<RemoveTrackCommand>(
        snapshot->frozenTrackId));
    commands.push_back(std::make_unique<SetTrackMixCommand>(
        returnTrack->id,
        before,
        after));
    commands.push_back(std::make_unique<SetToneSnapshotsCommand>(
        project.toneSnapshots,
        std::move(updated)));
    perform(std::make_unique<BatchProjectCommand>(
        "Unfreeze tone snapshot",
        std::move(commands)));
}

void MainComponent::captureMixerSnapshot()
{
    const auto rootId = project.rootTrackId(selectedTrackId);
    juce::String error;
    if (!captureCurrentPluginStates({ rootId }, error))
    {
        showError("Mixer snapshot failed", error);
        return;
    }
    const auto snapshot = MixerSnapshotService::capture(
        project,
        { rootId },
        "Mixer "
            + juce::String(
                static_cast<int>(project.mixerSnapshots.size() + 1)),
        error);
    if (!snapshot.has_value())
    {
        showError("Mixer snapshot failed", error);
        return;
    }
    perform(std::make_unique<AddMixerSnapshotCommand>(*snapshot));
}

void MainComponent::recallMixerSnapshot(const juce::String& snapshotId)
{
    const auto snapshot = std::find_if(
        project.mixerSnapshots.cbegin(),
        project.mixerSnapshots.cend(),
        [&snapshotId](const auto& candidate)
        {
            return candidate.id == snapshotId;
        });
    if (snapshot == project.mixerSnapshots.cend())
    {
        setStatus("The mixer snapshot no longer exists.", true);
        return;
    }
    perform(std::make_unique<RecallMixerSnapshotCommand>(*snapshot));
}

void MainComponent::updateTimelineSize()
{
    if (timelineViewport.getWidth() <= 0 || timelineViewport.getHeight() <= 0)
        return;

    timeline.setSize(timeline.preferredWidth(timelineViewport.getWidth()),
                     timeline.preferredHeight(timelineViewport.getHeight()));
}

void MainComponent::zoomTimeline(double factor,
                                 bool reset,
                                 std::optional<double> focalSeconds)
{
    const auto oldViewportX = timelineViewport.getViewPositionX();
    const auto focalOffset = focalSeconds.has_value()
        ? static_cast<int>(timeline.xForSeconds(*focalSeconds)) - oldViewportX
        : timelineViewport.getWidth() / 2;
    const auto newPixelsPerSecond = reset
        ? TimelineComponent::defaultPixelsPerSecond
        : timeline.getPixelsPerSecond() * factor;
    timeline.setPixelsPerSecond(newPixelsPerSecond);
    const auto percentage = static_cast<int>(std::round(
        timeline.getPixelsPerSecond()
        / TimelineComponent::defaultPixelsPerSecond
        * 100.0));
    zoomResetButton.setButtonText(juce::String(percentage) + "%");
    updateTimelineSize();

    const auto focusSeconds = focalSeconds.value_or(audioEngine.positionSeconds());
    const auto focusX = static_cast<int>(timeline.xForSeconds(focusSeconds));
    timelineViewport.setViewPosition(juce::jmax(0,
                                               focusX - focalOffset),
                                     timelineViewport.getViewPositionY());
    timeline.setViewportPosition(timelineViewport.getViewPositionX());
}

void MainComponent::setLeftPanelCollapsed(bool collapsed)
{
    leftPanelCollapsed = collapsed;
    leftPanelWidth = collapsed ? 64 : 286;
    sessionPanelToggleButton.setAccessibleLabel(
        collapsed ? "Show tracks" : "Hide tracks");
    sessionPanelToggleButton.setTooltip(
        collapsed ? "Show the session tracks pane"
                  : "Hide the session tracks pane");
    sessionPanelToggleButton.setToggleState(
        !collapsed,
        juce::dontSendNotification);
    for (auto* button : {
             &addTrackButton,
             &addBusButton,
             &importButton,
             &duplicateTrackButton,
             &deleteTrackButton,
             &trackingButton,
             &automationButton,
             &newMidiClipButton })
    {
        button->setShowLabel(!collapsed);
    }
    resized();
    repaint();
}

void MainComponent::setInspectorPanelVisible(bool visible)
{
    inspectorPanelWidth = visible ? 286 : 0;
    inspectorPanelToggleButton.setAccessibleLabel(
        visible ? "Hide inspector" : "Show inspector");
    inspectorPanelToggleButton.setTooltip(
        visible ? "Hide the inspector" : "Show the inspector");
    inspectorPanelToggleButton.setToggleState(
        visible,
        juce::dontSendNotification);
    resized();
    repaint();
}

void MainComponent::setMixerPanelVisible(bool visible)
{
    mixerPanelHeight = visible ? 480 : 0;
    mixerPanelToggleButton.setAccessibleLabel(
        visible ? "Hide mixer" : "Show mixer");
    mixerPanelToggleButton.setTooltip(
        visible ? "Hide the mixer" : "Show the mixer");
    mixerPanelToggleButton.setToggleState(
        visible,
        juce::dontSendNotification);
    resized();
    repaint();
}

void MainComponent::setMasteringWorkspaceVisible(bool visible)
{
    if (masteringWorkspaceVisible == visible)
        return;
    if (visible)
        stopTransportAndRecording();
    masteringWorkspaceVisible = visible;
    masteringWorkspace.setProjectPackage(projectPackage);
    masteringWorkspace.refresh();
    resized();
    repaint();
}

void MainComponent::projectChanged(bool writeRecovery, bool markDirty)
{
    ++projectRevision;
    commandManager.commandStatusChanged();
    if (markDirty)
        dirty = true;

    timeline.setProject(&project);
    if (selectedTrackId.isNotEmpty() && !project.isTrackVisible(selectedTrackId))
    {
        const auto visible = ArrangementEditing::visibleTracks(project);
        selectTrack(visible.empty() ? juce::String() : visible.front()->id);
    }
    else if (selectedClipId.isNotEmpty() && project.findClip(selectedClipId) == nullptr
             && project.findMidiClip(selectedClipId) == nullptr)
        selectTrack(selectedTrackId);
    midiEditor.setProject(&project);
    midiEditor.setSelection(selectedTrackId, selectedClipId);
    mixer->setProject(&project);
    routingPanel->setProject(&project);
    insertPanel->setProject(&project);
    masteringWorkspace.setProject(&project);
    masteringWorkspace.setProjectPackage(projectPackage);
    projectLabel.setProjectName(project.name, dirty);
    loopButton.setToggleState(project.loopEnabled, juce::dontSendNotification);
    loopButton.setAccessibleLabel(
        project.loopEnabled ? "Disable loop" : "Enable loop");
    loopButton.setTooltip(
        project.loopEnabled
            ? "Disable the configured loop"
            : "Enable the configured loop");
    metronomeButton.setToggleState(project.metronomeEnabled, juce::dontSendNotification);
    metronomeButton.setAccessibleLabel(
        project.metronomeEnabled
            ? "Disable metronome"
            : "Enable metronome");
    metronomeButton.setTooltip(
        project.metronomeEnabled
            ? "Disable the metronome"
            : "Enable the metronome");
    loopRangeButton.setTooltip(
        "Configure loop: " + juce::String(project.loopStartSeconds, 3) + " - "
        + juce::String(project.loopEndSeconds, 3) + " s ("
        + TransportEditing::musicalPositionText(project, project.loopStartSeconds) + " - "
        + TransportEditing::musicalPositionText(project, project.loopEndSeconds) + ")");
    undoButton.setEnabled(commandStack.canUndo());
    redoButton.setEnabled(commandStack.canRedo());
    updateInspector();
    updateTimelineSize();
    updateReducedIsolationMarker();

    ensureTrackInputsActive();
    if (const auto result = audioEngine.updateProject(project,
                                                      pluginRuntimeRequests()); result.failed())
        setStatus(result.getErrorMessage(), true);

    if (writeRecovery
        && projectPackage.exists()
        && preferences.autosaveEnabled())
        if (const auto result = ProjectFile::writeRecoveryPoint(project, projectPackage); result.failed())
            setStatus(result.getErrorMessage(), true);
    if (markDirty && projectPackage.exists())
    {
        if (const auto result =
                preferences.recordRecentProject(
                    projectPackage,
                    project.name);
            result.failed())
        {
            logError(
                "preferences.recent-projects",
                result.getErrorMessage());
        }
    }
}

void MainComponent::updateReducedIsolationMarker()
{
    if (!projectPackage.exists())
        return;
    std::vector<juce::String> insertIds;
    for (const auto& track : project.tracks)
        for (const auto& insert : track.inserts)
            if (!insert.isContainer() && !insert.bundledDevice
                && insert.bridgeMode != PluginBridgeMode::sandboxed)
                insertIds.push_back(insert.id);
    std::sort(insertIds.begin(), insertIds.end());
    juce::StringArray signatureParts;
    for (const auto& insertId : insertIds)
        signatureParts.add(insertId);
    const auto signature = signatureParts.joinIntoString("|");
    if (signature == reducedIsolationMarkerSignature)
        return;
    reducedIsolationMarkerSignature = signature;
    const auto result = insertIds.empty()
        ? ProjectFile::clearReducedIsolationMarker(projectPackage)
        : ProjectFile::writeReducedIsolationMarker(
              projectPackage,
              insertIds);
    if (result.failed())
        setStatus(result.getErrorMessage(), true);
}

std::vector<StudioAudioEngine::PluginRuntimeRequest> MainComponent::pluginRuntimeRequests() const
{
    return pluginRuntimeRequests(project);
}

std::vector<StudioAudioEngine::PluginRuntimeRequest>
MainComponent::pluginRuntimeRequests(const Project& sourceProject) const
{
    std::vector<StudioAudioEngine::PluginRuntimeRequest> requests;
    std::map<
        juce::String,
        std::shared_ptr<const AraDocumentDescriptor>> araDocuments;
    for (const auto& track : sourceProject.tracks)
    {
        if (!sourceProject.isTrackActive(track.id))
            continue;
        for (const auto& insert : track.inserts)
        {
            if (insert.isContainer())
                continue;
            StudioAudioEngine::PluginRuntimeRequest request;
            request.trackId = track.id;
            request.insertId = insert.id;
            request.name = insert.name;
            request.bypassed = PluginRack::isBypassed(track.inserts, insert);
            request.missing = false;
            request.bridgeMode = insert.bridgeMode;
            request.recoveryDisabled = insert.recoveryDisabled
                || (safeStartPlugins && !insert.bundledDevice);
            request.deviceIdentifier = insert.bundledDevice
                ? insert.pluginIdentifier
                : juce::String();
            if (!request.recoveryDisabled && insert.bridgeMode == PluginBridgeMode::araCompatibility)
            {
                auto& document = araDocuments[track.id];
                if (document == nullptr)
                {
                    document = AraDocumentHost::describeProject(
                        sourceProject,
                        track.id);
                }
                request.araDocument = document;
            }
            request.sidechainChannels = std::any_of(
                sourceProject.routingConnections.cbegin(),
                sourceProject.routingConnections.cend(),
                [&insert](const auto& route)
                {
                    return route.enabled
                        && route.kind == RouteKind::sidechain
                        && route.destination.insertId == insert.id;
                })
                ? 2
                : 0;
            request.latencySamples = insert.latencySamples;
            request.tailSeconds = insert.tailSeconds;
            request.catalogRevision = pluginCatalog.revision();
            request.description = insert.bundledDevice
                ? std::optional<juce::PluginDescription> {}
                : pluginCatalog.descriptionForIdentifier(
                      insert.pluginIdentifier);
            if (!insert.bundledDevice && !request.description.has_value())
                request.missing = true;

            if (!request.recoveryDisabled && insert.stateFile.isNotEmpty())
            {
                juce::String stateError;
                if (!projectPackage.exists()
                    || !PluginStateStore::load(
                        projectPackage,
                        { insert.stateFile, insert.stateHash },
                        request.state,
                        stateError))
                    request.missing = true;
            }

            requests.push_back(std::move(request));
        }
    }
    return requests;
}

bool MainComponent::performPreparedRender(std::unique_ptr<ProjectCommand> command)
{
    auto candidate = project;
    juce::String error;
    if (command == nullptr || !command->perform(candidate, error))
    {
        showError("Render placement failed", error.isNotEmpty() ? error : "The render edit is unavailable.");
        return false;
    }
    if (const auto prepared = audioEngine.validateProjectPreparation(candidate, pluginRuntimeRequests(candidate));
        prepared.failed())
    {
        showError("Render placement failed", prepared.getErrorMessage());
        return false;
    }
    return perform(std::move(command));
}

bool MainComponent::perform(std::unique_ptr<ProjectCommand> command)
{
    juce::String error;
    if (!commandStack.perform(std::move(command), project, error))
    {
        showError("Edit failed", error);
        return false;
    }

    projectChanged();
    return true;
}

void MainComponent::changeSelectedTrackState(const std::function<void(TrackMixState&)>& change)
{
    const auto* track = project.findTrack(selectedTrackId);
    if (track == nullptr)
        return;

    const auto before = TrackMixState::fromTrack(*track);
    auto after = before;
    change(after);
    perform(std::make_unique<SetTrackMixCommand>(track->id, before, after));
}

void MainComponent::changeTransportState(
    const std::function<void(ProjectTransportState&)>& change)
{
    const auto before = ProjectTransportState::fromProject(project);
    auto after = before;
    change(after);
    const auto same = [](double left, double right)
    {
        return std::abs(left - right) < 0.0000001;
    };
    if (same(before.tempo, after.tempo)
        && before.timeSignatureNumerator == after.timeSignatureNumerator
        && before.timeSignatureDenominator == after.timeSignatureDenominator
        && before.tempoChanges == after.tempoChanges
        && before.meterChanges == after.meterChanges
        && before.metronomeEnabled == after.metronomeEnabled
        && before.metronomeSubdivision == after.metronomeSubdivision
        && before.metronomeOutputChannel == after.metronomeOutputChannel
        && same(before.metronomeLevel, after.metronomeLevel)
        && same(before.metronomeAccentLevel, after.metronomeAccentLevel)
        && before.punchEnabled == after.punchEnabled
        && same(before.punchInSeconds, after.punchInSeconds)
        && same(before.punchOutSeconds, after.punchOutSeconds)
        && before.countInBars == after.countInBars
        && same(before.preRollSeconds, after.preRollSeconds)
        && same(before.postRollSeconds, after.postRollSeconds)
        && before.loopEnabled == after.loopEnabled
        && same(before.loopStartSeconds, after.loopStartSeconds)
        && same(before.loopEndSeconds, after.loopEndSeconds))
        return;
    perform(std::make_unique<SetProjectTransportCommand>(before, after));
}

void MainComponent::changeEditGroups(
    const std::function<void(std::vector<EditGroup>&)>& change)
{
    auto updated = project.editGroups;
    change(updated);
    perform(std::make_unique<SetEditGroupsCommand>(project.editGroups,
                                                   std::move(updated)));
}

void MainComponent::changeReampRoutes(
    const std::function<void(std::vector<ReampRoute>&)>& change)
{
    auto updated = project.reampRoutes;
    change(updated);
    perform(std::make_unique<SetReampRoutesCommand>(project.reampRoutes,
                                                    std::move(updated)));
}

void MainComponent::beginAutomationGesture(
    AutomationTarget target,
    juce::String laneName,
    double normalizedValue)
{
    activeAutomationGesture.reset();
    const auto* track = project.findTrack(target.trackId);
    if (track == nullptr
        || !track->automationArmed
        || track->automationMode == AutomationMode::read)
        return;

    activeAutomationGesture = ActiveAutomationGesture {
        std::move(target),
        std::move(laneName),
        audioEngine.positionSeconds(),
        juce::jlimit(0.0, 1.0, normalizedValue)
    };
}

void MainComponent::endAutomationGesture(
    const AutomationTarget& target,
    juce::String laneName,
    double normalizedValue)
{
    const auto endSeconds = audioEngine.positionSeconds();
    auto startSeconds = endSeconds;
    auto startValue = juce::jlimit(0.0, 1.0, normalizedValue);
    if (activeAutomationGesture.has_value()
        && sameAutomationTarget(
            activeAutomationGesture->target,
            target))
    {
        startSeconds = activeAutomationGesture->startSeconds;
        startValue = activeAutomationGesture->startValue;
        laneName = activeAutomationGesture->laneName;
    }
    activeAutomationGesture.reset();
    const auto* track = project.findTrack(target.trackId);
    const auto preview =
        track != nullptr
        && track->automationArmed
        && track->automationMode == AutomationMode::preview;
    recordAutomationGesture(
        target,
        std::move(laneName),
        startSeconds,
        endSeconds,
        startValue,
        normalizedValue);
    if (preview
        && (target.type == AutomationTargetType::pluginParameter
            || target.type
                == AutomationTargetType::deviceParameter))
    {
        juce::String error;
        if (!audioEngine.setPluginParameter(
                target.insertId,
                target.parameterIndex,
                static_cast<float>(startValue),
                error))
            setStatus(error, true);
    }
}

void MainComponent::commitAutomationPreview()
{
    if (pendingAutomationPreview.empty())
    {
        setStatus("No automation preview is ready.", true);
        return;
    }
    const auto statuses = audioEngine.pluginRuntimeStatuses();
    for (const auto& preview : pendingAutomationPreview.targets())
    {
        if (project.findTrack(preview.target.trackId) == nullptr)
        {
            setStatus("The preview automation target is unavailable.", true);
            return;
        }
        if (preview.target.type != AutomationTargetType::pluginParameter
            && preview.target.type != AutomationTargetType::deviceParameter)
            continue;
        const auto runtime = std::find_if(
            statuses.cbegin(), statuses.cend(), [&preview](const auto& candidate)
            {
                return candidate.trackId == preview.target.trackId
                    && candidate.insertId == preview.target.insertId
                    && candidate.state == StudioAudioEngine::PluginRuntimeStatus::State::ready;
            });
        if (runtime == statuses.cend()
            || std::none_of(runtime->parameters.cbegin(), runtime->parameters.cend(),
                [&preview](const auto& parameter)
                {
                    return parameter.index == preview.target.parameterIndex
                        && parameter.automatable
                        && (preview.target.parameterId.isEmpty()
                            || parameter.id == preview.target.parameterId);
                }))
        {
            setStatus("The preview automation target is unavailable.", true);
            return;
        }
    }
    const auto result = pendingAutomationPreview.commit(project, commandStack);
    if (result.failed())
    {
        setStatus(result.getErrorMessage(), true);
        return;
    }
    projectChanged();
    setStatus("Automation preview committed.");
}

void MainComponent::recordAutomationGesture(
    const AutomationTarget& target,
    juce::String laneName,
    double startSeconds,
    double endSeconds,
    double startValue,
    double endValue,
    std::optional<AutomationMode> modeOverride)
{
    const auto* track = project.findTrack(target.trackId);
    const auto mode = modeOverride.value_or(
        track != nullptr
            ? track->automationMode
            : AutomationMode::read);
    if (track == nullptr
        || (!track->automationArmed
            && !modeOverride.has_value())
        || mode == AutomationMode::read)
        return;
    if (mode == AutomationMode::preview)
    {
        const auto result = pendingAutomationPreview.stage({ {
            target,
            std::move(laneName),
            startSeconds,
            endSeconds,
            juce::jlimit(0.0, 1.0, startValue),
            juce::jlimit(0.0, 1.0, endValue)
        } });
        setStatus(result.failed() ? result.getErrorMessage() : "Automation preview ready to commit.",
                  result.failed());
        return;
    }

    const auto lane = std::find_if(
        project.automationLanes.cbegin(),
        project.automationLanes.cend(),
        [&target](const auto& candidate)
        {
            return sameAutomationTarget(
                candidate.target,
                target);
        });
    const auto timebase = lane != project.automationLanes.cend()
        ? lane->timebase
        : AutomationTimebase::seconds;
    const auto positionFor = [this, timebase](double seconds)
    {
        return timebase == AutomationTimebase::beats
            ? project.beatsAt(seconds)
            : seconds;
    };
    const auto written = AutomationRecorder::writeGesture(
        lane != project.automationLanes.cend() ? &*lane : nullptr,
        target,
        std::move(laneName),
        mode,
        {
            positionFor(startSeconds),
            positionFor(endSeconds),
            juce::jlimit(0.0, 1.0, startValue),
            juce::jlimit(0.0, 1.0, endValue)
        });
    if (!written.has_value())
        return;
    if (lane == project.automationLanes.cend())
    {
        perform(std::make_unique<AddAutomationLaneCommand>(
            *written));
        return;
    }
    perform(std::make_unique<SetAutomationLaneCommand>(
        *lane,
        *written));
}

LinkedClipSelection MainComponent::linkedClipsAt(
    const juce::String& clipId,
    double seconds) const
{
    return studio::linkedClipsAt(project, clipId, seconds);
}

bool MainComponent::updateLinkedClips(
    const juce::String& clipId,
    const juce::String& commandName,
    const std::function<bool(AudioClip&, const AudioClip&, juce::String&)>& update)
{
    const auto* selected = project.findClip(clipId);
    const auto* selectedTrack = project.findTrackContainingClip(clipId);
    if (selected == nullptr || selectedTrack == nullptr)
        return false;
    const auto reference = selected->startSeconds + selected->durationSeconds * 0.5;
    const auto linked = linkedClipsAt(clipId, reference);
    if (!linked.isComplete())
    {
        setStatus("Every linked track needs an active clip for this operation.", true);
        return false;
    }

    juce::String error;
    std::vector<std::unique_ptr<ProjectCommand>> commands;
    for (const auto& linkedId : linked.clipIds)
    {
        const auto* before = project.findClip(linkedId);
        const auto* track = project.findTrackContainingClip(linkedId);
        if (before == nullptr || track == nullptr)
            continue;
        auto after = *before;
        if (!update(after, *before, error))
        {
            showError(commandName + " failed",
                      error.isNotEmpty() ? error : "The clip could not be updated.");
            return false;
        }
        commands.push_back(std::make_unique<SetClipStateCommand>(
            track->id,
            *before,
            std::move(after),
            commandName));
    }
    return perform(std::make_unique<BatchProjectCommand>(
        linked.isLinked() ? commandName + " on linked clips" : commandName,
        std::move(commands)));
}

Track MainComponent::makeRecordingVersionTrack(const Track& parent) const
{
    const auto versionNumber = std::accumulate(
        project.tracks.cbegin(),
        project.tracks.cend(),
        0,
        [&parent](int maximum, const auto& track)
        {
            return track.parentTrackId == parent.id
                ? std::max(maximum, track.versionNumber)
                : maximum;
        })
        + 1;

    Track version;
    version.name = "v" + juce::String(versionNumber);
    version.parentTrackId = parent.id;
    version.versionNumber = versionNumber;
    version.type = TrackType::audio;
    version.volumeDecibels = 0.0f;
    version.pan = 0.0f;
    version.armed = false;
    version.inputChannel = parent.inputChannel;
    version.stereoInput = parent.stereoInput;
    version.inputMonitoring = parent.inputMonitoring;
    version.colour = parent.colour;
    return version;
}

Track* MainComponent::recordingTrack()
{
    if (auto* selected = project.findTrack(selectedTrackId);
        selected != nullptr && selected->type == TrackType::audio && selected->armed)
        return selected;

    const auto iterator = std::find_if(project.tracks.begin(), project.tracks.end(), [](const auto& track)
    {
        return track.type == TrackType::audio && track.armed;
    });
    return iterator == project.tracks.end() ? nullptr : &*iterator;
}

bool MainComponent::hasActiveRecordingTargets() const noexcept
{
    return !activeRecordingTargets.empty()
        || !activeMidiRecordingTrackIds.empty();
}

void MainComponent::setStatus(const juce::String& message,
                              bool error,
                              bool addToHistory)
{
    if (error)
        lastWorkspaceCommandFailed = true;
    if (error
        && (!statusIsError
            || statusPanel.latestMessage() != message))
    {
        logError("ui.status", message);
    }
    statusIsError = error;
    if (addToHistory)
        statusPanel.pushMessage(message, error);
    else
        statusPanel.setLiveMessage(message, error);
}

void MainComponent::showError(const juce::String& title, const juce::String& message)
{
    setStatus(message, true);
    juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon, title, message);
}

juce::String MainComponent::positionText(double seconds, const Project& project)
{
    const auto musical = project.musicalPositionAt(seconds);
    const auto minutes = static_cast<int>(seconds) / 60;
    const auto wholeSeconds = static_cast<int>(seconds) % 60;
    const auto milliseconds = static_cast<int>(std::fmod(seconds, 1.0) * 1000.0);

    return juce::String(musical.bar).paddedLeft('0', 3)
        + "."
        + juce::String(musical.beat).paddedLeft('0', 2)
        + "."
        + juce::String(musical.ticks).paddedLeft('0', 3)
        + "   "
        + juce::String(minutes).paddedLeft('0', 2)
        + ":"
        + juce::String(wholeSeconds).paddedLeft('0', 2)
        + "."
        + juce::String(milliseconds).paddedLeft('0', 3);
}
}

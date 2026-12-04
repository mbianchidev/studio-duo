#include "ProjectCommands.h"
#include "PluginRack.h"

#include "midi/MidiEditing.h"
#include "reamp/ReampSnapshotService.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace studio
{
namespace
{
bool editableTrack(const Project& project, const juce::String& id, juce::String& error)
{
    if (project.findTrack(id) == nullptr)
    {
        error = "The editing target track is unavailable.";
        return false;
    }
    if (project.isTrackFrozen(id))
    {
        error = "Unfreeze the track before editing its clips, processors or routing.";
        return false;
    }
    return true;
}

bool editableClip(const Project& project, const juce::String& id, juce::String& error)
{
    const auto* track = project.findTrackContainingClip(id);
    if (track == nullptr)
        track = project.findTrackContainingMidiClip(id);
    return editableTrack(project, track != nullptr ? track->id : juce::String(), error);
}

bool validProjectMarker(const ProjectMarker& marker)
{
    return marker.id.trim().isNotEmpty()
        && marker.name.trim().isNotEmpty()
        && std::isfinite(marker.timeSeconds)
        && marker.timeSeconds >= 0.0;
}

void insertProjectMarker(std::vector<ProjectMarker>& markers,
                         const ProjectMarker& marker)
{
    const auto insertion = std::lower_bound(
        markers.begin(),
        markers.end(),
        marker.timeSeconds,
        [](const auto& existing, double position)
        {
            return existing.timeSeconds < position;
        });
    markers.insert(insertion, marker);
}

bool validSongSection(const SongSection& section)
{
    return section.id.trim().isNotEmpty()
        && section.name.trim().isNotEmpty()
        && std::isfinite(section.timeSeconds)
        && section.timeSeconds >= 0.0;
}

void insertSongSection(std::vector<SongSection>& sections,
                       const SongSection& section)
{
    const auto insertion = std::lower_bound(
        sections.begin(),
        sections.end(),
        section.timeSeconds,
        [](const auto& existing, double position)
        {
            return existing.timeSeconds < position;
        });
    sections.insert(insertion, section);
}

template <typename Change>
bool hasSectionPoint(const std::vector<Change>& changes,
                     const juce::String& sectionId)
{
    return std::any_of(changes.cbegin(), changes.cend(),
                       [&sectionId](const auto& change)
                       {
                           return change.sectionId == sectionId;
                       });
}

template <typename Change>
void removeSectionPoints(std::vector<Change>& changes,
                         const juce::String& sectionId)
{
    changes.erase(
        std::remove_if(changes.begin(), changes.end(),
                       [&sectionId](const auto& change)
                       {
                           return change.sectionId == sectionId;
                       }),
        changes.end());
}

template <typename Change>
void sortTransportChanges(std::vector<Change>& changes)
{
    std::stable_sort(changes.begin(), changes.end(),
                     [](const auto& left, const auto& right)
                     {
                         return left.timeSeconds < right.timeSeconds;
                     });
}

template <typename Change>
bool moveSectionPoints(std::vector<Change>& changes,
                       const SongSection& section,
                       const juce::String& mapName,
                       juce::String& error)
{
    if (std::any_of(
            changes.cbegin(), changes.cend(),
            [&section](const auto& change)
            {
                return change.sectionId != section.id
                    && juce::exactlyEqual(change.timeSeconds, section.timeSeconds);
            }))
    {
        error = "Moving the section would collide with an existing " + mapName + " point.";
        return false;
    }
    for (auto& change : changes)
        if (change.sectionId == section.id)
            change.timeSeconds = section.timeSeconds;
    sortTransportChanges(changes);
    return true;
}

template <typename Change, typename ApplySettings>
bool setSectionPoint(std::vector<Change>& changes,
                     const SongSection& section,
                     bool enabled,
                     ApplySettings applySettings,
                     const juce::String& mapName,
                     juce::String& error)
{
    if (!enabled)
    {
        removeSectionPoints(changes, section.id);
        return true;
    }

    auto target = std::find_if(
        changes.begin(), changes.end(),
        [&section](const auto& change)
        {
            return change.sectionId == section.id;
        });
    for (auto candidate = changes.begin(); candidate != changes.end(); ++candidate)
    {
        if (candidate == target
            || !juce::exactlyEqual(candidate->timeSeconds, section.timeSeconds))
            continue;
        if (candidate->sectionId.isNotEmpty())
        {
            error = "The section cannot overwrite another section's " + mapName + " point.";
            return false;
        }
        if (target != changes.end())
        {
            error = "Multiple " + mapName + " points collide with the section position.";
            return false;
        }
        target = candidate;
    }
    if (target == changes.end())
    {
        changes.emplace_back();
        target = changes.end() - 1;
    }
    target->timeSeconds = section.timeSeconds;
    target->sectionId = section.id;
    applySettings(*target);
    sortTransportChanges(changes);
    return true;
}

bool hasMainAudioOutput(TrackType type)
{
    return type == TrackType::audio
        || type == TrackType::instrument
        || type == TrackType::aux
        || type == TrackType::bus;
}

void appendStableIdComponent(juce::String& id,
                             const juce::String& component)
{
    id << ":" << component.length() << ":" << component;
}

juce::String generatedMidiRoutingDestinationId(
    const juce::String& sourceTrackId,
    const juce::String& routingTemplateId,
    const juce::String& outputId)
{
    juce::String id { "midi-routing-destination" };
    appendStableIdComponent(id, sourceTrackId);
    appendStableIdComponent(id, routingTemplateId);
    appendStableIdComponent(id, outputId);
    return id;
}

bool validateAutomationTarget(const Project& project,
                              const AutomationTarget& target,
                              juce::String& error)
{
    if (project.isTrackFrozen(target.trackId))
    {
        const auto* frozen = project.findTrack(target.trackId);
        const auto* source = frozen != nullptr ? project.findTrack(frozen->freezeSourceTrackId) : nullptr;
        if (source == nullptr || source->frozenTrackId.isNotEmpty() || !project.isTrackMixEditable(target.trackId))
        {
            error = "Unfreeze the track before editing its automation.";
            return false;
        }
    }
    const auto* track = project.findTrack(target.trackId);
    if (track == nullptr)
    {
        error = "The automation target track is unavailable.";
        return false;
    }
    if (target.type == AutomationTargetType::vcaVolume
        && track->type != TrackType::vca)
    {
        error = "VCA automation requires a VCA track.";
        return false;
    }
    if (target.type == AutomationTargetType::controlRoomDim
        && track->type != TrackType::controlRoom)
    {
        error = "Control-room dim automation requires a control-room track.";
        return false;
    }
    if (target.type == AutomationTargetType::sendGain
        || target.type == AutomationTargetType::sendPan
        || target.type == AutomationTargetType::sendMute)
    {
        const auto* route = project.findRoutingConnection(
            target.routeId);
        if (route == nullptr
            || route->sourceTrackId != target.trackId
            || route->signalType != SignalType::audio
            || route->kind == RouteKind::mainOutput
            || route->kind == RouteKind::controlRoom)
        {
            error = "The automation target route is unavailable.";
            return false;
        }
    }
    if (target.type == AutomationTargetType::pluginParameter
        || target.type == AutomationTargetType::deviceParameter)
    {
        const auto insert = std::find_if(
            track->inserts.cbegin(),
            track->inserts.cend(),
            [&target](const auto& candidate)
            {
                return candidate.id == target.insertId;
            });
        if (insert == track->inserts.cend()
            || (target.parameterId.isEmpty()
                && target.parameterIndex < 0))
        {
            error = "The automation target insert or parameter is unavailable.";
            return false;
        }
        if (target.type == AutomationTargetType::deviceParameter
            && !insert->bundledDevice)
        {
            error = "Device automation requires a bundled device insert.";
            return false;
        }
    }
    return true;
}
}

RenameProjectCommand::RenameProjectCommand(juce::String replacementName)
    : newName(std::move(replacementName).trim())
{
}

juce::String RenameProjectCommand::name() const
{
    return "Rename song";
}

bool RenameProjectCommand::perform(Project& project, juce::String& error)
{
    if (newName.isEmpty() || juce::File::createLegalFileName(newName).isEmpty())
    {
        error = "A song name must contain a valid filename character.";
        return false;
    }
    if (!capturedOriginal)
    {
        oldName = project.name;
        capturedOriginal = true;
    }
    project.name = newName;
    return true;
}

void RenameProjectCommand::undo(Project& project)
{
    project.name = oldName;
}

bool CommandStack::perform(std::unique_ptr<ProjectCommand> command,
                           Project& project,
                           juce::String& error)
{
    if (command == nullptr || !command->perform(project, error))
        return false;

    commands.erase(commands.begin() + static_cast<std::ptrdiff_t>(nextCommand), commands.end());
    commands.push_back(std::move(command));
    nextCommand = commands.size();
    return true;
}

bool CommandStack::undo(Project& project)
{
    if (!canUndo())
        return false;

    commands[--nextCommand]->undo(project);
    return true;
}

bool CommandStack::redo(Project& project, juce::String& error)
{
    if (!canRedo() || !commands[nextCommand]->perform(project, error))
        return false;

    ++nextCommand;
    return true;
}

void CommandStack::clear()
{
    commands.clear();
    nextCommand = 0;
}

bool CommandStack::canUndo() const noexcept
{
    return nextCommand > 0;
}

bool CommandStack::canRedo() const noexcept
{
    return nextCommand < commands.size();
}

juce::String CommandStack::undoName() const
{
    return canUndo() ? commands[nextCommand - 1]->name() : juce::String();
}

juce::String CommandStack::redoName() const
{
    return canRedo() ? commands[nextCommand]->name() : juce::String();
}

BatchProjectCommand::BatchProjectCommand(
    juce::String name,
    std::vector<std::unique_ptr<ProjectCommand>> commandsToRun)
    : commandName(std::move(name)),
      commands(std::move(commandsToRun))
{
}

juce::String BatchProjectCommand::name() const
{
    return commandName;
}

bool BatchProjectCommand::perform(Project& project, juce::String& error)
{
    auto completed = std::size_t { 0 };
    for (; completed < commands.size(); ++completed)
    {
        if (commands[completed] != nullptr
            && commands[completed]->perform(project, error))
            continue;

        while (completed > 0)
            commands[--completed]->undo(project);
        if (error.isEmpty())
            error = "A linked edit command could not be completed.";
        return false;
    }
    return true;
}

void BatchProjectCommand::undo(Project& project)
{
    for (auto iterator = commands.rbegin(); iterator != commands.rend(); ++iterator)
        if (*iterator != nullptr)
            (*iterator)->undo(project);
}

AddProjectMarkerCommand::AddProjectMarkerCommand(
    ProjectMarker markerToAdd)
    : marker(std::move(markerToAdd))
{
}

juce::String AddProjectMarkerCommand::name() const
{
    return "Add marker";
}

bool AddProjectMarkerCommand::perform(Project& project,
                                      juce::String& error)
{
    marker.name = marker.name.trim();
    if (!validProjectMarker(marker)
        || project.findMarker(marker.id) != nullptr)
    {
        error = "A marker needs a unique ID, a name, and a finite non-negative timeline position.";
        return false;
    }
    insertProjectMarker(project.markers, marker);
    return true;
}

void AddProjectMarkerCommand::undo(Project& project)
{
    std::erase_if(project.markers, [this](const auto& existing)
    {
        return existing.id == marker.id;
    });
}

SetProjectMarkerCommand::SetProjectMarkerCommand(
    ProjectMarker before,
    ProjectMarker after)
    : oldMarker(std::move(before)),
      newMarker(std::move(after))
{
    newMarker.name = newMarker.name.trim();
}

juce::String SetProjectMarkerCommand::name() const
{
    return "Edit marker";
}

bool SetProjectMarkerCommand::perform(Project& project,
                                      juce::String& error)
{
    if (oldMarker.id != newMarker.id
        || !validProjectMarker(oldMarker)
        || !validProjectMarker(newMarker))
    {
        error = "A marker edit must keep its ID and have a name and a finite non-negative timeline position.";
        return false;
    }
    const auto marker = std::find_if(
        project.markers.begin(),
        project.markers.end(),
        [this](const auto& existing)
        {
            return existing.id == oldMarker.id;
        });
    if (marker == project.markers.end())
    {
        error = "The marker no longer exists.";
        return false;
    }
    project.markers.erase(marker);
    insertProjectMarker(project.markers, newMarker);
    return true;
}

void SetProjectMarkerCommand::undo(Project& project)
{
    const auto marker = std::find_if(
        project.markers.begin(),
        project.markers.end(),
        [this](const auto& existing)
        {
            return existing.id == oldMarker.id;
        });
    if (marker == project.markers.end())
        return;
    project.markers.erase(marker);
    insertProjectMarker(project.markers, oldMarker);
}

RemoveProjectMarkerCommand::RemoveProjectMarkerCommand(
    juce::String markerToRemove)
    : markerId(std::move(markerToRemove))
{
}

juce::String RemoveProjectMarkerCommand::name() const
{
    return "Remove marker";
}

bool RemoveProjectMarkerCommand::perform(Project& project,
                                         juce::String& error)
{
    const auto marker = std::find_if(
        project.markers.begin(),
        project.markers.end(),
        [this](const auto& existing)
        {
            return existing.id == markerId;
        });
    if (markerId.trim().isEmpty() || marker == project.markers.end())
    {
        error = "The marker no longer exists.";
        return false;
    }
    removedMarker = *marker;
    project.markers.erase(marker);
    return true;
}

void RemoveProjectMarkerCommand::undo(Project& project)
{
    if (removedMarker.has_value())
        insertProjectMarker(project.markers, *removedMarker);
}

AddSongSectionCommand::AddSongSectionCommand(SongSection sectionToAdd)
    : section(std::move(sectionToAdd))
{
}

juce::String AddSongSectionCommand::name() const
{
    return "Add song section";
}

bool AddSongSectionCommand::perform(Project& project, juce::String& error)
{
    section.name = section.name.trim();
    const auto duplicate = std::find_if(
        project.sections.cbegin(),
        project.sections.cend(),
        [this](const auto& existing)
        {
            return existing.id == section.id
                || std::abs(existing.timeSeconds - section.timeSeconds) < 0.0001;
        });
    if (!validSongSection(section)
        || duplicate != project.sections.cend())
    {
        error = "A song section needs a unique ID, a name, and a unique finite non-negative timeline position.";
        return false;
    }
    if (section.clickSettings.has_value()
        && !section.clickSettings->validate(error))
        return false;

    insertSongSection(project.sections, section);
    return true;
}

void AddSongSectionCommand::undo(Project& project)
{
    project.sections.erase(
        std::remove_if(project.sections.begin(),
                       project.sections.end(),
                       [this](const auto& existing)
                       {
                           return existing.id == section.id;
                       }),
        project.sections.end());
}

SetSongSectionCommand::SetSongSectionCommand(
    SongSection before,
    SongSection after)
    : oldSection(std::move(before)),
      newSection(std::move(after))
{
    newSection.name = newSection.name.trim();
}

juce::String SetSongSectionCommand::name() const
{
    return "Edit song section";
}

bool SetSongSectionCommand::perform(Project& project, juce::String& error)
{
    if (oldSection.id != newSection.id
        || !validSongSection(oldSection)
        || !validSongSection(newSection))
    {
        error = "A song section edit must keep its ID and have a name and a finite non-negative timeline position.";
        return false;
    }

    const auto section = std::find_if(
        project.sections.begin(),
        project.sections.end(),
        [this](const auto& existing)
        {
            return existing.id == oldSection.id;
        });
    if (section == project.sections.end())
    {
        error = "The song section no longer exists.";
        return false;
    }
    if (!project.validateTransport(error))
        return false;
    const auto duplicate = std::any_of(
        project.sections.cbegin(),
        project.sections.cend(),
        [this](const auto& existing)
        {
            return existing.id != newSection.id
                && std::abs(existing.timeSeconds - newSection.timeSeconds)
                       < 0.0001;
        });
    if (duplicate)
    {
        error = "Song sections require unique timeline positions.";
        return false;
    }

    const auto movesPosition = !juce::exactlyEqual(section->timeSeconds, newSection.timeSeconds);
    const auto movesTempo = movesPosition
        && hasSectionPoint(project.tempoChanges, oldSection.id);
    const auto movesMeter = movesPosition
        && hasSectionPoint(project.meterChanges, oldSection.id);
    auto replacement = newSection;
    replacement.clickSettings = section->clickSettings;
    auto candidate = project;
    *candidate.findSection(oldSection.id) = replacement;
    if ((movesTempo
         && !moveSectionPoints(candidate.tempoChanges, replacement, "tempo", error))
        || (movesMeter
            && !moveSectionPoints(candidate.meterChanges, replacement, "meter", error))
        || !candidate.validateTransport(error))
        return false;

    if (!capturedOriginal)
    {
        oldSection = *section;
        if (movesTempo)
            oldTempoChanges = project.tempoChanges;
        if (movesMeter)
            oldMeterChanges = project.meterChanges;
        capturedOriginal = true;
    }
    project.sections.erase(section);
    insertSongSection(project.sections, replacement);
    if (movesTempo)
        project.tempoChanges = std::move(candidate.tempoChanges);
    if (movesMeter)
        project.meterChanges = std::move(candidate.meterChanges);
    return true;
}

void SetSongSectionCommand::undo(Project& project)
{
    if (!capturedOriginal)
        return;

    const auto section = std::find_if(
        project.sections.begin(),
        project.sections.end(),
        [this](const auto& existing)
        {
            return existing.id == oldSection.id;
        });
    if (section != project.sections.end())
    {
        project.sections.erase(section);
        insertSongSection(project.sections, oldSection);
        if (oldTempoChanges.has_value())
            project.tempoChanges = *oldTempoChanges;
        if (oldMeterChanges.has_value())
            project.meterChanges = *oldMeterChanges;
    }
}

RemoveSongSectionCommand::RemoveSongSectionCommand(
    juce::String sectionToRemove)
    : sectionId(std::move(sectionToRemove))
{
}

juce::String RemoveSongSectionCommand::name() const
{
    return "Remove song section";
}

bool RemoveSongSectionCommand::perform(Project& project, juce::String& error)
{
    const auto section = std::find_if(
        project.sections.begin(),
        project.sections.end(),
        [this](const auto& existing)
        {
            return existing.id == sectionId;
        });
    if (sectionId.trim().isEmpty() || section == project.sections.end())
    {
        error = "The song section no longer exists.";
        return false;
    }
    if (!removedSection.has_value())
    {
        removedSection = *section;
        if (hasSectionPoint(project.tempoChanges, sectionId))
            oldTempoChanges = project.tempoChanges;
        if (hasSectionPoint(project.meterChanges, sectionId))
            oldMeterChanges = project.meterChanges;
    }
    removeSectionPoints(project.tempoChanges, sectionId);
    removeSectionPoints(project.meterChanges, sectionId);
    project.sections.erase(section);
    return true;
}

void RemoveSongSectionCommand::undo(Project& project)
{
    if (removedSection.has_value())
    {
        insertSongSection(project.sections, *removedSection);
        if (oldTempoChanges.has_value())
            project.tempoChanges = *oldTempoChanges;
        if (oldMeterChanges.has_value())
            project.meterChanges = *oldMeterChanges;
    }
}

SetSectionTransportCommand::SetSectionTransportCommand(
    juce::String targetSectionId,
    SectionTransportSettings replacementSettings)
    : sectionId(std::move(targetSectionId)),
      settings(std::move(replacementSettings))
{
}

juce::String SetSectionTransportCommand::name() const
{
    return "Change section transport settings";
}

bool SetSectionTransportCommand::perform(Project& project, juce::String& error)
{
    auto* section = project.findSection(sectionId);
    if (section == nullptr)
    {
        error = "The song section no longer exists.";
        return false;
    }
    if (!project.validateTransport(error))
        return false;

    auto candidate = project;
    auto* candidateSection = candidate.findSection(sectionId);
    if (!setSectionPoint(
            candidate.tempoChanges, *candidateSection, settings.tempoBpm.has_value(),
            [this](auto& change)
            {
                change.bpm = *settings.tempoBpm;
            },
            "tempo", error)
        || !setSectionPoint(
            candidate.meterChanges, *candidateSection, settings.timeSignature.has_value(),
            [this](auto& change)
            {
                change.numerator = settings.timeSignature->numerator;
                change.denominator = settings.timeSignature->denominator;
            },
            "meter", error))
        return false;
    if (settings.tempoBpm.has_value())
    {
        const auto point = std::find_if(
            candidate.tempoChanges.begin(), candidate.tempoChanges.end(),
            [this](const auto& change)
            {
                return change.sectionId == sectionId;
            });
        // Incoming ramps are stored on the preceding actual tempo point.
        if (point != candidate.tempoChanges.begin())
            (point - 1)->rampToNext = settings.rampFromPrevious;
        else if (candidateSection->timeSeconds > 0.0 && settings.rampFromPrevious)
            candidate.tempoChanges.insert(
                candidate.tempoChanges.begin(), { 0.0, candidate.tempo, true });
    }
    candidateSection->clickSettings = settings.clickSettings;
    if (!candidate.validateTransport(error))
        return false;

    if (!capturedOriginal)
    {
        oldTempoChanges = project.tempoChanges;
        oldMeterChanges = project.meterChanges;
        oldClickSettings = section->clickSettings;
        capturedOriginal = true;
    }
    project.tempoChanges = std::move(candidate.tempoChanges);
    project.meterChanges = std::move(candidate.meterChanges);
    section->clickSettings = std::move(candidateSection->clickSettings);
    return true;
}

void SetSectionTransportCommand::undo(Project& project)
{
    auto* section = project.findSection(sectionId);
    if (!capturedOriginal || section == nullptr)
        return;
    project.tempoChanges = oldTempoChanges;
    project.meterChanges = oldMeterChanges;
    section->clickSettings = oldClickSettings;
}

AddTrackCommand::AddTrackCommand(Track trackToAdd, juce::String beforeId,
                                 std::optional<RoutingConnection> mainOutput)
    : track(std::move(trackToAdd)), beforeTrackId(std::move(beforeId)), outputRoute(std::move(mainOutput))
{
}

juce::String AddTrackCommand::name() const
{
    return "Add track";
}

bool AddTrackCommand::perform(Project& project, juce::String& error)
{
    if (!project.canAddTracks(1, error))
        return false;
    if (project.findTrack(track.id) != nullptr)
    {
        error = "A track with the same ID already exists.";
        return false;
    }

    if (track.parentTrackId.isNotEmpty())
    {
        if (track.outputTrackId.isNotEmpty())
        {
            error = "Version lanes follow their parent track output.";
            return false;
        }
        const auto parent = std::find_if(project.tracks.begin(),
                                         project.tracks.end(),
                                         [this](const auto& candidate)
        {
            return candidate.id == track.parentTrackId;
        });
        if (parent == project.tracks.end() || parent->type != TrackType::audio)
        {
            error = "A version lane requires an existing audio parent track.";
            return false;
        }

        auto insertion = parent + 1;
        while (insertion != project.tracks.end()
               && insertion->parentTrackId == track.parentTrackId)
            ++insertion;
        insertionIndex = static_cast<std::size_t>(std::distance(project.tracks.begin(), insertion));
        project.tracks.insert(insertion, track);
        return true;
    }

    const auto master = std::find_if(project.tracks.begin(), project.tracks.end(), [this](const auto& candidate)
    {
        return beforeTrackId.isNotEmpty() ? candidate.id == beforeTrackId
                                         : candidate.type == TrackType::master;
    });
    if (beforeTrackId.isNotEmpty() && master == project.tracks.end())
    {
        error = "The requested track insertion position is unavailable.";
        return false;
    }

    insertionIndex = static_cast<std::size_t>(std::distance(project.tracks.begin(), master));
    project.tracks.insert(project.tracks.begin() + static_cast<std::ptrdiff_t>(insertionIndex), track);
    if (hasMainAudioOutput(track.type))
    {
        if (!project.validateTrackOutput(track.id, track.outputTrackId, error))
        {
            project.tracks.erase(project.tracks.begin()
                                 + static_cast<std::ptrdiff_t>(insertionIndex));
            return false;
        }
        if (!outputRoute.has_value())
        {
            RoutingConnection route;
            route.name = "Main output";
            route.kind = RouteKind::mainOutput;
            route.sourceTrackId = track.id;
            route.destination.type = RouteEndpointType::track;
            route.destination.trackId = project.resolvedOutputTrackId(track);
            outputRoute = std::move(route);
        }
        project.routingConnections.push_back(*outputRoute);
    }
    if (!project.validateRoutingGraph(error))
    {
        project.routingConnections.erase(
            std::remove_if(
                project.routingConnections.begin(),
                project.routingConnections.end(),
                [this](const auto& connection)
                {
                    return outputRoute.has_value()
                        && connection.id == outputRoute->id;
                }),
            project.routingConnections.end());
        project.tracks.erase(project.tracks.begin()
                             + static_cast<std::ptrdiff_t>(insertionIndex));
        return false;
    }
    return true;
}

void AddTrackCommand::undo(Project& project)
{
    project.tracks.erase(std::remove_if(project.tracks.begin(), project.tracks.end(), [this](const auto& candidate)
    {
        return candidate.id == track.id;
    }), project.tracks.end());
    if (outputRoute.has_value())
    {
        project.routingConnections.erase(
            std::remove_if(
                project.routingConnections.begin(),
                project.routingConnections.end(),
                [this](const auto& connection)
                {
                    return connection.id == outputRoute->id;
                }),
            project.routingConnections.end());
    }
}

RenameTrackCommand::RenameTrackCommand(juce::String trackToRename,
                                       juce::String replacementName)
    : trackId(std::move(trackToRename)),
      newName(std::move(replacementName).trim())
{
}

juce::String RenameTrackCommand::name() const
{
    return "Rename track";
}

bool RenameTrackCommand::perform(Project& project, juce::String& error)
{
    auto* track = project.findTrack(trackId);
    if (track == nullptr)
    {
        error = "The track to rename no longer exists.";
        return false;
    }
    if (newName.isEmpty())
    {
        error = "A track name cannot be empty.";
        return false;
    }

    if (!capturedOriginal)
    {
        oldName = track->name;
        capturedOriginal = true;
    }
    track->name = newName;
    return true;
}

void RenameTrackCommand::undo(Project& project)
{
    if (auto* track = project.findTrack(trackId))
        track->name = oldName;
}

AddClipCommand::AddClipCommand(juce::String destinationTrackId, AudioClip clipToAdd)
    : trackId(std::move(destinationTrackId)),
      clip(std::move(clipToAdd))
{
}

juce::String AddClipCommand::name() const
{
    return "Add clip";
}

bool AddClipCommand::perform(Project& project, juce::String& error)
{
    if (!editableTrack(project, trackId, error))
        return false;
    auto* track = project.findTrack(trackId);
    if (track == nullptr || track->type == TrackType::master)
    {
        error = "The destination audio track is unavailable.";
        return false;
    }

    if (project.findClip(clip.id) != nullptr)
    {
        error = "A clip with the same ID already exists.";
        return false;
    }

    insertionIndex = track->clips.size();
    track->clips.push_back(clip);
    return true;
}

void AddClipCommand::undo(Project& project)
{
    if (auto* track = project.findTrack(trackId))
        track->clips.erase(std::remove_if(track->clips.begin(), track->clips.end(), [this](const auto& candidate)
        {
            return candidate.id == clip.id;
        }), track->clips.end());
}

DuplicateClipCommand::DuplicateClipCommand(juce::String clipToDuplicate)
    : sourceClipId(std::move(clipToDuplicate))
{
}

juce::String DuplicateClipCommand::name() const
{
    return "Duplicate clip";
}

bool DuplicateClipCommand::perform(Project& project, juce::String& error)
{
    if (!editableClip(project, sourceClipId, error))
        return false;
    if (!createdDuplicate)
    {
        auto* track = project.findTrackContainingClip(sourceClipId);
        if (track == nullptr || track->type == TrackType::master)
        {
            error = "The clip to duplicate no longer exists.";
            return false;
        }

        const auto source = std::find_if(
            track->clips.cbegin(),
            track->clips.cend(),
            [this](const auto& candidate)
            {
                return candidate.id == sourceClipId;
            });
        if (source == track->clips.cend())
        {
            error = "The clip to duplicate no longer exists.";
            return false;
        }

        trackId = track->id;
        duplicatedClip = *source;
        duplicatedClip.id = juce::Uuid().toString();
        insertionIndex = static_cast<std::size_t>(
            std::distance(track->clips.cbegin(), source) + 1);
        createdDuplicate = true;
    }

    auto* track = project.findTrack(trackId);
    if (track == nullptr || track->type == TrackType::master)
    {
        error = "The destination audio track is unavailable.";
        return false;
    }
    if (project.findClip(duplicatedClip.id) != nullptr)
    {
        error = "The duplicated clip already exists.";
        return false;
    }

    const auto index = std::min(insertionIndex, track->clips.size());
    track->clips.insert(
        track->clips.begin() + static_cast<std::ptrdiff_t>(index),
        duplicatedClip);
    return true;
}

void DuplicateClipCommand::undo(Project& project)
{
    if (auto* track = project.findTrackContainingClip(duplicatedClip.id))
    {
        track->clips.erase(
            std::remove_if(
                track->clips.begin(),
                track->clips.end(),
                [this](const auto& candidate)
                {
                    return candidate.id == duplicatedClip.id;
                }),
            track->clips.end());
    }
}

const juce::String& DuplicateClipCommand::duplicatedClipId() const noexcept
{
    return duplicatedClip.id;
}

const juce::String& DuplicateClipCommand::duplicatedTrackId() const noexcept
{
    return trackId;
}

AddRecordingTakeCommand::AddRecordingTakeCommand(std::vector<Track> tracksToAdd)
    : tracks(std::move(tracksToAdd))
{
}

juce::String AddRecordingTakeCommand::name() const
{
    return tracks.size() == 1 ? "Record take" : "Record multitrack take";
}

bool AddRecordingTakeCommand::perform(Project& project, juce::String& error)
{
    if (!project.canAddTracks(tracks.size(), error))
        return false;
    if (tracks.empty())
    {
        error = "A recording take must contain at least one track.";
        return false;
    }

    for (std::size_t index = 0; index < tracks.size(); ++index)
    {
        const auto& track = tracks[index];
        const auto* parent = project.findTrack(track.parentTrackId);
        if (track.type != TrackType::audio
            || track.parentTrackId.isEmpty()
            || parent == nullptr
            || parent->type != TrackType::audio)
        {
            error = "Every recording take requires an existing audio parent track.";
            return false;
        }
        if (track.versionNumber <= 0 || track.clips.size() != 1)
        {
            error = "Every recording take requires one version number and one audio clip.";
            return false;
        }
        if (project.findTrack(track.id) != nullptr)
        {
            error = "A recording take track with the same ID already exists.";
            return false;
        }

        for (std::size_t otherIndex = 0; otherIndex < tracks.size(); ++otherIndex)
        {
            if (index == otherIndex)
                continue;

            const auto& other = tracks[otherIndex];
            if (track.id == other.id
                || (track.parentTrackId == other.parentTrackId
                    && track.versionNumber == other.versionNumber))
            {
                error = "Recording take tracks must have unique IDs and version numbers.";
                return false;
            }
        }

        const auto versionExists = std::any_of(
            project.tracks.cbegin(),
            project.tracks.cend(),
            [&track](const auto& candidate)
            {
                return candidate.parentTrackId == track.parentTrackId
                    && candidate.versionNumber == track.versionNumber;
            });
        if (versionExists)
        {
            error = "A recording take with the same version number already exists.";
            return false;
        }
    }

    if (!capturedOriginal)
    {
        for (const auto& track : tracks)
        {
            if (std::none_of(parentCollapseStates.cbegin(),
                             parentCollapseStates.cend(),
                             [&track](const auto& state)
                             {
                                 return state.first == track.parentTrackId;
                             }))
            {
                parentCollapseStates.emplace_back(
                    track.parentTrackId,
                    project.findTrack(track.parentTrackId)->versionsCollapsed);
                parentActiveTakeStates.emplace_back(
                    track.parentTrackId,
                    project.findTrack(track.parentTrackId)->activeTakeTrackId);
                parentCompStates.emplace_back(
                    track.parentTrackId,
                    project.findTrack(track.parentTrackId)->compRegions);
            }
        }
        capturedOriginal = true;
    }

    for (const auto& track : tracks)
    {
        const auto parent = std::find_if(project.tracks.begin(),
                                         project.tracks.end(),
                                         [&track](const auto& candidate)
        {
            return candidate.id == track.parentTrackId;
        });
        auto insertion = parent + 1;
        while (insertion != project.tracks.end()
               && insertion->parentTrackId == track.parentTrackId)
            ++insertion;
        project.tracks.insert(insertion, track);
    }

    for (const auto& [parentId, collapsed] : parentCollapseStates)
        if (auto* parent = project.findTrack(parentId))
        {
            parent->versionsCollapsed = collapsed;
            const auto newest = std::max_element(
                tracks.cbegin(),
                tracks.cend(),
                [&parentId](const auto& left, const auto& right)
                {
                    const auto leftVersion =
                        left.parentTrackId == parentId
                        ? left.versionNumber
                        : -1;
                    const auto rightVersion =
                        right.parentTrackId == parentId
                        ? right.versionNumber
                        : -1;
                    return leftVersion < rightVersion;
                });
            if (newest != tracks.cend()
                && newest->parentTrackId == parentId)
                parent->activeTakeTrackId = newest->id;
        }

    for (const auto& [parentId, previousComp] : parentCompStates)
    {
        auto* parent = project.findTrack(parentId);
        if (parent == nullptr)
            continue;
        parent->compRegions = previousComp;
        const auto previousActiveTake = std::find_if(
            parentActiveTakeStates.cbegin(),
            parentActiveTakeStates.cend(),
            [&parentId](const auto& state) { return state.first == parentId; });
        if (parent->compRegions.empty() && previousActiveTake != parentActiveTakeStates.cend())
        {
            if (const auto* previousTake = project.findTrack(previousActiveTake->second);
                previousTake != nullptr && previousTake->parentTrackId == parentId)
            {
                for (const auto& clip : previousTake->clips)
                {
                    CompRegion region;
                    region.sourceTrackId = previousTake->id;
                    region.startSeconds = clip.startSeconds;
                    region.durationSeconds = clip.durationSeconds;
                    parent->compRegions = replaceCompRegion(parent->compRegions, std::move(region));
                }
            }
        }

        std::vector<const Track*> newTakes;
        for (const auto& track : tracks)
            if (track.parentTrackId == parentId)
                newTakes.push_back(&track);
        std::stable_sort(newTakes.begin(), newTakes.end(),
                         [](const auto* left, const auto* right)
                         { return left->versionNumber < right->versionNumber; });
        for (const auto* take : newTakes)
        {
            const auto& clip = take->clips.front();
            CompRegion region;
            region.sourceTrackId = take->id;
            region.startSeconds = clip.startSeconds;
            region.durationSeconds = clip.durationSeconds;
            parent->compRegions = replaceCompRegion(parent->compRegions, std::move(region));
        }
    }

    return true;
}

void AddRecordingTakeCommand::undo(Project& project)
{
    project.tracks.erase(
        std::remove_if(project.tracks.begin(),
                       project.tracks.end(),
                       [this](const auto& candidate)
                       {
                           return std::any_of(tracks.cbegin(),
                                              tracks.cend(),
                                              [&candidate](const auto& recorded)
                                              {
                                                  return candidate.id == recorded.id;
                                              });
                       }),
        project.tracks.end());

    for (const auto& [parentId, collapsed] : parentCollapseStates)
        if (auto* parent = project.findTrack(parentId))
            parent->versionsCollapsed = collapsed;
    for (const auto& [parentId, activeTakeId] :
         parentActiveTakeStates)
        if (auto* parent = project.findTrack(parentId))
            parent->activeTakeTrackId = activeTakeId;
    for (const auto& [parentId, comp] : parentCompStates)
        if (auto* parent = project.findTrack(parentId))
            parent->compRegions = comp;
}

MoveClipCommand::MoveClipCommand(juce::String clipToMove,
                                 double destinationSeconds,
                                 juce::String destinationTrackId)
    : clipId(std::move(clipToMove)),
      newTrackId(std::move(destinationTrackId)),
      newStartSeconds(std::max(0.0, destinationSeconds))
{
}

juce::String MoveClipCommand::name() const
{
    return "Move clip";
}

bool MoveClipCommand::perform(Project& project, juce::String& error)
{
    if (!editableClip(project, clipId, error)
        || (newTrackId.isNotEmpty() && !editableTrack(project, newTrackId, error)))
        return false;
    auto* sourceTrack = project.findTrackContainingClip(clipId);
    if (sourceTrack == nullptr)
    {
        error = "The clip to move no longer exists.";
        return false;
    }

    auto* destinationTrack = newTrackId.isEmpty()
        ? sourceTrack
        : project.findTrack(newTrackId);
    if (destinationTrack == nullptr || destinationTrack->type != TrackType::audio)
    {
        error = "Audio clips can only be moved to an audio track.";
        return false;
    }

    const auto sourceIterator = std::find_if(sourceTrack->clips.begin(),
                                             sourceTrack->clips.end(),
                                             [this](const auto& candidate)
    {
        return candidate.id == clipId;
    });
    if (sourceIterator == sourceTrack->clips.end())
    {
        error = "The clip to move no longer exists.";
        return false;
    }

    if (!capturedOriginal)
    {
        oldTrackId = sourceTrack->id;
        oldClipIndex = static_cast<std::size_t>(std::distance(sourceTrack->clips.begin(),
                                                              sourceIterator));
        oldStartSeconds = sourceIterator->startSeconds;
        if (newTrackId.isEmpty())
            newTrackId = sourceTrack->id;
        capturedOriginal = true;
    }

    if (sourceTrack == destinationTrack)
    {
        sourceIterator->startSeconds = newStartSeconds;
        return true;
    }

    auto movedClip = *sourceIterator;
    movedClip.startSeconds = newStartSeconds;
    sourceTrack->clips.erase(sourceIterator);
    destinationTrack->clips.push_back(std::move(movedClip));
    return true;
}

void MoveClipCommand::undo(Project& project)
{
    auto* currentTrack = project.findTrackContainingClip(clipId);
    auto* originalTrack = project.findTrack(oldTrackId);
    if (currentTrack == nullptr || originalTrack == nullptr)
        return;

    const auto iterator = std::find_if(currentTrack->clips.begin(),
                                       currentTrack->clips.end(),
                                       [this](const auto& candidate)
    {
        return candidate.id == clipId;
    });
    if (iterator == currentTrack->clips.end())
        return;

    if (currentTrack == originalTrack)
    {
        iterator->startSeconds = oldStartSeconds;
        return;
    }

    auto movedClip = *iterator;
    movedClip.startSeconds = oldStartSeconds;
    currentTrack->clips.erase(iterator);
    const auto index = std::min(oldClipIndex, originalTrack->clips.size());
    originalTrack->clips.insert(originalTrack->clips.begin() + static_cast<std::ptrdiff_t>(index),
                                std::move(movedClip));
}

SetClipStateCommand::SetClipStateCommand(juce::String targetTrackId,
                                         AudioClip before,
                                         AudioClip after,
                                         juce::String name)
    : trackId(std::move(targetTrackId)),
      oldClip(std::move(before)),
      newClip(std::move(after)),
      commandName(std::move(name))
{
}

juce::String SetClipStateCommand::name() const
{
    return commandName;
}

bool SetClipStateCommand::perform(Project& project, juce::String& error)
{
    if (!editableTrack(project, trackId, error))
        return false;
    auto* track = project.findTrack(trackId);
    if (track == nullptr || oldClip.id != newClip.id)
    {
        error = "The clip processing target is unavailable.";
        return false;
    }
    const auto clip = std::find_if(track->clips.begin(),
                                   track->clips.end(),
                                   [this](const auto& candidate)
    {
        return candidate.id == newClip.id;
    });
    if (clip == track->clips.end())
    {
        error = "The clip processing target no longer exists.";
        return false;
    }
    *clip = newClip;
    return true;
}

void SetClipStateCommand::undo(Project& project)
{
    auto* track = project.findTrack(trackId);
    if (track == nullptr)
        return;
    const auto clip = std::find_if(track->clips.begin(),
                                   track->clips.end(),
                                   [this](const auto& candidate)
    {
        return candidate.id == oldClip.id;
    });
    if (clip != track->clips.end())
        *clip = oldClip;
}

TrimClipCommand::TrimClipCommand(juce::String clipToTrim,
                                 double destinationStartSeconds,
                                 double destinationSourceOffsetSeconds,
                                 double destinationDurationSeconds)
    : clipId(std::move(clipToTrim)),
      newStartSeconds(std::max(0.0, destinationStartSeconds)),
      newSourceOffsetSeconds(std::max(0.0, destinationSourceOffsetSeconds)),
      newDurationSeconds(destinationDurationSeconds)
{
}

juce::String TrimClipCommand::name() const
{
    return "Trim clip";
}

bool TrimClipCommand::perform(Project& project, juce::String& error)
{
    if (!editableClip(project, clipId, error))
        return false;
    auto* clip = project.findClip(clipId);
    if (clip == nullptr)
    {
        error = "The clip to trim no longer exists.";
        return false;
    }
    if (newDurationSeconds < 0.001)
    {
        error = "A clip must remain at least one millisecond long.";
        return false;
    }
    if (newSourceOffsetSeconds < clip->sourceRangeStartSeconds - 0.0001
        || newSourceOffsetSeconds + newDurationSeconds > clip->sourceRangeEnd() + 0.0001)
    {
        error = "The trim extends beyond this clip's recoverable source range.";
        return false;
    }

    if (!capturedOriginal)
    {
        originalClip = *clip;
        capturedOriginal = true;
    }

    auto updated = originalClip;
    const auto startDelta = newStartSeconds - originalClip.startSeconds;
    updated.startSeconds = newStartSeconds;
    updated.sourceOffsetSeconds = newSourceOffsetSeconds;
    updated.durationSeconds = newDurationSeconds;
    if (std::abs(startDelta) > 0.0001)
    {
        for (auto& marker : updated.warpMarkers)
            marker.timelineOffsetSeconds -= startDelta;
        updated.warpMarkers.erase(
            std::remove_if(updated.warpMarkers.begin(),
                           updated.warpMarkers.end(),
                           [](const auto& marker)
                           {
                               return marker.timelineOffsetSeconds <= 0.0;
                           }),
            updated.warpMarkers.end());
        updated.fadeInSeconds = std::max(0.0,
                                         originalClip.fadeInSeconds - startDelta);
    }
    updated.warpMarkers.erase(
        std::remove_if(updated.warpMarkers.begin(),
                       updated.warpMarkers.end(),
                       [&updated](const auto& marker)
                       {
                           return marker.timelineOffsetSeconds
                               >= updated.durationSeconds;
                       }),
        updated.warpMarkers.end());
    updated.fadeInSeconds = std::min(updated.fadeInSeconds,
                                     updated.durationSeconds);
    updated.fadeOutSeconds = std::min(updated.fadeOutSeconds,
                                      updated.durationSeconds);
    *clip = std::move(updated);
    return true;
}

void TrimClipCommand::undo(Project& project)
{
    if (auto* clip = project.findClip(clipId))
        *clip = originalClip;
}

SplitClipCommand::SplitClipCommand(juce::String clipToSplit, double splitPositionSeconds)
    : clipId(std::move(clipToSplit)),
      splitSeconds(splitPositionSeconds)
{
}

juce::String SplitClipCommand::name() const
{
    return "Split clip";
}

bool SplitClipCommand::perform(Project& project, juce::String& error)
{
    if (!editableClip(project, clipId, error))
        return false;
    auto* track = project.findTrackContainingClip(clipId);
    auto* clip = project.findClip(clipId);
    if (track == nullptr || clip == nullptr)
    {
        error = "The clip to split no longer exists.";
        return false;
    }

    if (splitSeconds <= clip->startSeconds + 0.001 || splitSeconds >= clip->endSeconds() - 0.001)
    {
        error = "Move the playhead inside the selected clip before splitting.";
        return false;
    }
    if (clip->reversed)
    {
        error = "Consolidate a reversed clip before splitting it.";
        return false;
    }

    const auto iterator = std::find_if(track->clips.begin(), track->clips.end(), [this](const auto& candidate)
    {
        return candidate.id == clipId;
    });

    if (!capturedOriginal)
    {
        original = *clip;
        trackId = track->id;
        clipIndex = static_cast<std::size_t>(std::distance(track->clips.begin(), iterator));
        rightSide = original;
        rightSide.id = juce::Uuid().toString();
        rightSide.name = original.name + " B";
        capturedOriginal = true;
    }

    const auto leftDuration = splitSeconds - original.startSeconds;
    const auto splitSourceSeconds = original.sourceSecondsAt(leftDuration);
    auto leftSide = original;
    leftSide.durationSeconds = leftDuration;
    leftSide.sourceRangeEndSeconds = splitSourceSeconds;
    leftSide.fadeOutSeconds = 0.0;
    leftSide.warpMarkers.erase(
        std::remove_if(leftSide.warpMarkers.begin(),
                       leftSide.warpMarkers.end(),
                       [leftDuration](const auto& marker)
                       {
                           return marker.timelineOffsetSeconds
                               >= leftDuration;
                       }),
        leftSide.warpMarkers.end());
    const auto rightId = rightSide.id;
    rightSide = original;
    rightSide.id = rightId;
    rightSide.name = original.name + " B";
    rightSide.startSeconds = splitSeconds;
    rightSide.sourceOffsetSeconds = splitSourceSeconds;
    rightSide.sourceRangeStartSeconds = splitSourceSeconds;
    rightSide.sourceRangeEndSeconds = original.sourceRangeEnd();
    rightSide.durationSeconds = original.durationSeconds - leftDuration;
    rightSide.fadeInSeconds = 0.0;
    for (auto& marker : rightSide.warpMarkers)
        marker.timelineOffsetSeconds -= leftDuration;
    rightSide.warpMarkers.erase(
        std::remove_if(rightSide.warpMarkers.begin(),
                       rightSide.warpMarkers.end(),
                       [this](const auto& marker)
                       {
                           return marker.timelineOffsetSeconds <= 0.0
                               || marker.timelineOffsetSeconds
                                      >= rightSide.durationSeconds;
                       }),
        rightSide.warpMarkers.end());

    *iterator = std::move(leftSide);
    track->clips.insert(iterator + 1, rightSide);
    return true;
}

void SplitClipCommand::undo(Project& project)
{
    auto* track = project.findTrack(trackId);
    if (track == nullptr)
        return;

    track->clips.erase(std::remove_if(track->clips.begin(), track->clips.end(), [this](const auto& candidate)
    {
        return candidate.id == clipId || candidate.id == rightSide.id;
    }), track->clips.end());

    const auto index = std::min(clipIndex, track->clips.size());
    track->clips.insert(track->clips.begin() + static_cast<std::ptrdiff_t>(index), original);
}

DeleteClipCommand::DeleteClipCommand(juce::String clipToDelete)
    : clipId(std::move(clipToDelete))
{
}

juce::String DeleteClipCommand::name() const
{
    return "Delete clip";
}

bool DeleteClipCommand::perform(Project& project, juce::String& error)
{
    if (!editableClip(project, clipId, error))
        return false;
    auto* track = project.findTrackContainingClip(clipId);
    if (track == nullptr)
    {
        error = "The clip to delete no longer exists.";
        return false;
    }

    const auto iterator = std::find_if(track->clips.begin(), track->clips.end(), [this](const auto& candidate)
    {
        return candidate.id == clipId;
    });

    if (!capturedOriginal)
    {
        deletedClip = *iterator;
        trackId = track->id;
        clipIndex = static_cast<std::size_t>(std::distance(track->clips.begin(), iterator));
        capturedOriginal = true;
    }

    track->clips.erase(iterator);
    return true;
}

void DeleteClipCommand::undo(Project& project)
{
    if (auto* track = project.findTrack(trackId))
    {
        const auto index = std::min(clipIndex, track->clips.size());
        track->clips.insert(track->clips.begin() + static_cast<std::ptrdiff_t>(index), deletedClip);
    }
}

AddMidiClipCommand::AddMidiClipCommand(juce::String destinationTrackId,
                                       MidiClip clipToAdd)
    : trackId(std::move(destinationTrackId)),
      clip(std::move(clipToAdd))
{
}

juce::String AddMidiClipCommand::name() const
{
    return "Add MIDI clip";
}

bool AddMidiClipCommand::perform(Project& project, juce::String& error)
{
    if (!editableTrack(project, trackId, error))
        return false;
    auto* track = project.findTrack(trackId);
    if (track == nullptr
        || track->parentTrackId.isNotEmpty()
        || (track->type != TrackType::midi
            && track->type != TrackType::instrument))
    {
        error = "The destination MIDI or instrument track is unavailable.";
        return false;
    }
    if (project.findMidiClip(clip.id) != nullptr)
    {
        error = "A MIDI clip with the same ID already exists.";
        return false;
    }
    juce::String validationError;
    if (!MidiClip::fromVar(clip.toVar(), validationError).has_value())
    {
        error = "The MIDI clip is invalid: " + validationError;
        return false;
    }
    if (clip.drumMapId.isNotEmpty()
        && project.findDrumMap(clip.drumMapId) == nullptr)
    {
        error = "The MIDI clip references an unavailable drum map.";
        return false;
    }
    insertionIndex = track->midiClips.size();
    track->midiClips.push_back(clip);
    return true;
}

void AddMidiClipCommand::undo(Project& project)
{
    if (auto* track = project.findTrack(trackId))
    {
        track->midiClips.erase(
            std::remove_if(
                track->midiClips.begin(),
                track->midiClips.end(),
                [this](const auto& candidate)
                {
                    return candidate.id == clip.id;
                }),
            track->midiClips.end());
    }
}

SetMidiClipStateCommand::SetMidiClipStateCommand(
    juce::String destinationTrackId,
    MidiClip before,
    MidiClip after,
    juce::String name)
    : trackId(std::move(destinationTrackId)),
      oldClip(std::move(before)),
      newClip(std::move(after)),
      commandName(std::move(name))
{
}

juce::String SetMidiClipStateCommand::name() const
{
    return commandName;
}

bool SetMidiClipStateCommand::perform(Project& project,
                                      juce::String& error)
{
    if (!editableTrack(project, trackId, error))
        return false;
    if (oldClip.id != newClip.id || newClip.id.isEmpty())
    {
        error = "MIDI clip edits must preserve the clip ID.";
        return false;
    }
    auto* clip = find(project);
    if (clip == nullptr)
    {
        error = "The MIDI clip to edit no longer exists.";
        return false;
    }
    juce::String validationError;
    if (!MidiClip::fromVar(newClip.toVar(), validationError).has_value())
    {
        error = "The edited MIDI clip is invalid: " + validationError;
        return false;
    }
    const auto* drumMap = newClip.drumMapId.isNotEmpty()
        ? project.findDrumMap(newClip.drumMapId)
        : nullptr;
    if (newClip.drumMapId.isNotEmpty() && drumMap == nullptr)
    {
        error = "The edited MIDI clip references unavailable drum map '"
            + newClip.drumMapId
            + "'. Select an available drum map or clear the clip's drum-map assignment.";
        return false;
    }
    for (const auto& note : newClip.notes)
    {
        if (note.drumMapEntryId.isEmpty())
            continue;
        if (drumMap == nullptr)
        {
            error = "MIDI note '" + note.id
                + "' references drum-map entry '"
                + note.drumMapEntryId
                + "', but the edited clip has no drum map. Select a drum map for the clip or clear the note's drum metadata.";
            return false;
        }
        if (drumMap->entryForId(note.drumMapEntryId) == nullptr)
        {
            error = "MIDI note '" + note.id
                + "' references unavailable drum-map entry '"
                + note.drumMapEntryId + "' in drum map '"
                + drumMap->id
                + "'. Remap the note or clear its drum metadata.";
            return false;
        }
    }
    *clip = newClip;
    return true;
}

void SetMidiClipStateCommand::undo(Project& project)
{
    if (auto* clip = find(project))
        *clip = oldClip;
}

MidiClip* SetMidiClipStateCommand::find(Project& project) const
{
    auto* track = project.findTrack(trackId);
    if (track == nullptr)
        return nullptr;
    const auto iterator = std::find_if(
        track->midiClips.begin(),
        track->midiClips.end(),
        [this](const auto& candidate)
        {
            return candidate.id == oldClip.id;
        });
    return iterator == track->midiClips.end() ? nullptr : &*iterator;
}

DeleteMidiClipCommand::DeleteMidiClipCommand(juce::String clipToDelete)
    : clipId(std::move(clipToDelete))
{
}

juce::String DeleteMidiClipCommand::name() const
{
    return "Delete MIDI clip";
}

bool DeleteMidiClipCommand::perform(Project& project,
                                    juce::String& error)
{
    if (!editableClip(project, clipId, error))
        return false;
    auto* track = project.findTrackContainingMidiClip(clipId);
    if (track == nullptr)
    {
        error = "The MIDI clip to delete no longer exists.";
        return false;
    }
    const auto iterator = std::find_if(
        track->midiClips.begin(),
        track->midiClips.end(),
        [this](const auto& candidate) { return candidate.id == clipId; });
    if (iterator == track->midiClips.end())
    {
        error = "The MIDI clip to delete no longer exists.";
        return false;
    }
    if (!capturedOriginal)
    {
        deletedClip = *iterator;
        trackId = track->id;
        clipIndex = static_cast<std::size_t>(
            std::distance(track->midiClips.begin(), iterator));
        capturedOriginal = true;
    }
    track->midiClips.erase(iterator);
    return true;
}

void DeleteMidiClipCommand::undo(Project& project)
{
    if (auto* track = project.findTrack(trackId))
    {
        const auto index = std::min(clipIndex, track->midiClips.size());
        track->midiClips.insert(
            track->midiClips.begin()
                + static_cast<std::ptrdiff_t>(index),
            deletedClip);
    }
}

ProjectMidiResources ProjectMidiResources::fromProject(
    const Project& project)
{
    return {
        project.drumMaps,
        project.midiPatterns,
        project.midiRoutingTemplates
    };
}

SetProjectMidiResourcesCommand::SetProjectMidiResourcesCommand(
    ProjectMidiResources before,
    ProjectMidiResources after,
    juce::String name)
    : oldResources(std::move(before)),
      newResources(std::move(after)),
      commandName(std::move(name))
{
}

juce::String SetProjectMidiResourcesCommand::name() const
{
    return commandName;
}

bool SetProjectMidiResourcesCommand::perform(Project& project,
                                             juce::String& error)
{
    auto candidate = project;
    apply(candidate, newResources);
    if (!Project::fromVar(candidate.toVar(), error).has_value())
        return false;
    apply(project, newResources);
    return true;
}

void SetProjectMidiResourcesCommand::undo(Project& project)
{
    apply(project, oldResources);
}

void SetProjectMidiResourcesCommand::apply(
    Project& project,
    const ProjectMidiResources& resources)
{
    project.drumMaps = resources.drumMaps;
    project.midiPatterns = resources.patterns;
    project.midiRoutingTemplates = resources.routingTemplates;
}

ApplyMidiRoutingTemplateCommand::ApplyMidiRoutingTemplateCommand(
    juce::String sourceTrackId,
    MidiRoutingTemplate routingTemplate)
    : trackId(std::move(sourceTrackId)),
      routing(std::move(routingTemplate))
{
}

juce::String ApplyMidiRoutingTemplateCommand::name() const
{
    return "Apply MIDI routing template";
}

bool ApplyMidiRoutingTemplateCommand::perform(Project& project,
                                              juce::String& error)
{
    const auto* source = project.findTrack(trackId);
    if (source == nullptr
        || source->parentTrackId.isNotEmpty()
        || (source->type != TrackType::midi
            && source->type != TrackType::instrument))
    {
        error = "MIDI routing templates require a root MIDI or instrument track.";
        return false;
    }

    if (!prepared)
    {
        juce::String validationError;
        if (!MidiRoutingTemplate::fromVar(
                 routing.toVar(),
                 validationError)
                 .has_value())
        {
            error = "The MIDI routing template is invalid: "
                + validationError;
            return false;
        }

        auto candidate = project;
        auto plannedClips = source->midiClips;
        const auto master = std::find_if(
            candidate.tracks.cbegin(),
            candidate.tracks.cend(),
            [](const auto& track)
            {
                return track.type == TrackType::master;
            });
        const auto insertionIndex = static_cast<std::size_t>(
            std::distance(candidate.tracks.cbegin(), master));
        auto addedTrackCount = std::size_t { 0 };

        for (const auto& output : routing.outputs)
        {
            juce::String destinationId = output.destinationTrackId;
            if (destinationId.isEmpty())
            {
                destinationId = generatedMidiRoutingDestinationId(
                    trackId,
                    routing.id,
                    output.id);
                if (candidate.findTrack(destinationId) == nullptr)
                {
                    Track destination;
                    destination.id = destinationId;
                    destination.name = output.name;
                    destination.type = TrackType::midi;
                    destination.colour = source->colour;
                    const auto index = std::min(
                        insertionIndex + addedTrackCount,
                        candidate.tracks.size());
                    candidate.tracks.insert(
                        candidate.tracks.begin()
                            + static_cast<std::ptrdiff_t>(index),
                        std::move(destination));
                    ++addedTrackCount;
                }
            }

            const auto* destination =
                candidate.findTrack(destinationId);
            if (destination == nullptr
                || destination->parentTrackId.isNotEmpty()
                || (destination->type != TrackType::midi
                    && destination->type != TrackType::instrument)
                || destination->id == trackId)
            {
                error = "MIDI routing-template output '"
                    + output.name
                    + "' references an unavailable destination track.";
                return false;
            }

            const auto route = std::find_if(
                candidate.routingConnections.begin(),
                candidate.routingConnections.end(),
                [&destinationId, &output, this](const auto& connection)
                {
                    return connection.signalType == SignalType::midi
                        && connection.sourceTrackId == trackId
                        && connection.destination.type
                            == RouteEndpointType::track
                        && connection.destination.trackId
                            == destinationId
                        && connection.midiChannel
                            == output.midiChannel;
                });
            if (route == candidate.routingConnections.end())
            {
                RoutingConnection connection;
                connection.name = output.name;
                connection.signalType = SignalType::midi;
                connection.kind = RouteKind::send;
                connection.midiChannel = output.midiChannel;
                connection.sourceTrackId = trackId;
                connection.destination.type = RouteEndpointType::track;
                connection.destination.trackId = destinationId;
                candidate.routingConnections.push_back(
                    std::move(connection));
            }
            else
            {
                route->name = output.name;
                route->kind = RouteKind::send;
                route->enabled = true;
            }

            for (auto& clip : plannedClips)
            {
                for (auto& note : clip.notes)
                {
                    if (std::find(
                            output.pitches.cbegin(),
                            output.pitches.cend(),
                            note.pitch)
                        != output.pitches.cend())
                        note.channel = output.midiChannel;
                }
            }
        }

        auto* plannedSource = candidate.findTrack(trackId);
        if (plannedSource == nullptr)
        {
            error =
                "The MIDI routing source disappeared while planning the template.";
            return false;
        }
        plannedSource->midiClips = std::move(plannedClips);
        if (!candidate.validateRoutingGraph(error))
            return false;

        oldTracks = project.tracks;
        newTracks = std::move(candidate.tracks);
        oldConnections = project.routingConnections;
        newConnections = std::move(candidate.routingConnections);
        prepared = true;
    }

    auto candidate = project;
    candidate.tracks = newTracks;
    candidate.routingConnections = newConnections;
    if (!candidate.validateRoutingGraph(error))
        return false;

    project.tracks = newTracks;
    project.routingConnections = newConnections;
    return true;
}

void ApplyMidiRoutingTemplateCommand::undo(Project& project)
{
    project.tracks = oldTracks;
    project.routingConnections = oldConnections;
}

SetActiveTakeCommand::SetActiveTakeCommand(juce::String parentTrackId,
                                           juce::String activeTakeTrackId)
    : parentId(std::move(parentTrackId)),
      newActiveTakeId(std::move(activeTakeTrackId))
{
}

juce::String SetActiveTakeCommand::name() const
{
    return "Select active take";
}

bool SetActiveTakeCommand::perform(Project& project, juce::String& error)
{
    if (!editableTrack(project, parentId, error))
        return false;
    auto* parent = project.findTrack(parentId);
    if (parent == nullptr || parent->parentTrackId.isNotEmpty())
    {
        error = "The take parent track is unavailable.";
        return false;
    }
    if (newActiveTakeId.isNotEmpty())
    {
        const auto* take = project.findTrack(newActiveTakeId);
        if (take == nullptr || take->parentTrackId != parentId)
        {
            error = "The selected take does not belong to this parent track.";
            return false;
        }
    }

    if (!capturedOriginal)
    {
        oldActiveTakeId = parent->activeTakeTrackId;
        capturedOriginal = true;
    }
    parent->activeTakeTrackId = newActiveTakeId;
    return true;
}

void SetActiveTakeCommand::undo(Project& project)
{
    if (auto* parent = project.findTrack(parentId))
        parent->activeTakeTrackId = oldActiveTakeId;
}

SetCompRegionsCommand::SetCompRegionsCommand(juce::String parentTrackId,
                                             std::vector<CompRegion> before,
                                             std::vector<CompRegion> after)
    : parentId(std::move(parentTrackId)),
      oldRegions(std::move(before)),
      newRegions(std::move(after))
{
}

juce::String SetCompRegionsCommand::name() const
{
    return "Change comp";
}

bool SetCompRegionsCommand::perform(Project& project, juce::String& error)
{
    if (!editableTrack(project, parentId, error))
        return false;
    if (!validate(project, parentId, newRegions, error))
        return false;
    project.findTrack(parentId)->compRegions = newRegions;
    return true;
}

void SetCompRegionsCommand::undo(Project& project)
{
    if (auto* parent = project.findTrack(parentId))
        parent->compRegions = oldRegions;
}

bool SetCompRegionsCommand::validate(const Project& project,
                                     const juce::String& parentId,
                                     const std::vector<CompRegion>& regions,
                                     juce::String& error)
{
    const auto* parent = project.findTrack(parentId);
    if (parent == nullptr || parent->parentTrackId.isNotEmpty())
    {
        error = "The comp parent track is unavailable.";
        return false;
    }

    auto previousEnd = 0.0;
    for (const auto& region : regions)
    {
        const auto* take = project.findTrack(region.sourceTrackId);
        if (region.id.isEmpty()
            || region.durationSeconds <= 0.0
            || region.startSeconds < previousEnd - 0.0001
            || take == nullptr
            || take->parentTrackId != parentId)
        {
            error = "Comp regions must be ordered, non-overlapping, and reference a take lane.";
            return false;
        }
        previousEnd = region.endSeconds();
    }
    return true;
}

SetEditGroupsCommand::SetEditGroupsCommand(std::vector<EditGroup> before,
                                           std::vector<EditGroup> after)
    : oldGroups(std::move(before)),
      newGroups(std::move(after))
{
}

juce::String SetEditGroupsCommand::name() const
{
    return "Change edit groups";
}

bool SetEditGroupsCommand::perform(Project& project, juce::String& error)
{
    if (!validate(project, newGroups, error))
        return false;
    project.editGroups = newGroups;
    return true;
}

void SetEditGroupsCommand::undo(Project& project)
{
    project.editGroups = oldGroups;
}

bool SetEditGroupsCommand::validate(const Project& project,
                                    const std::vector<EditGroup>& groups,
                                    juce::String& error)
{
    std::vector<juce::String> assignedTracks;
    for (const auto& group : groups)
    {
        if (group.id.isEmpty()
            || group.name.trim().isEmpty()
            || group.trackIds.size() < 2
            || group.quantizeStrength < 0.0
            || group.quantizeStrength > 1.0)
        {
            error = "Edit groups need a name, at least two tracks, and valid quantize strength.";
            return false;
        }

        for (const auto& trackId : group.trackIds)
        {
            const auto* track = project.findTrack(trackId);
            if (track == nullptr
                || track->type != TrackType::audio
                || track->parentTrackId.isNotEmpty()
                || std::find(assignedTracks.cbegin(),
                             assignedTracks.cend(),
                             trackId) != assignedTracks.cend())
            {
                error = "Edit group tracks must be unique audio parent tracks.";
                return false;
            }
            assignedTracks.push_back(trackId);
        }

        if (std::find(group.trackIds.cbegin(),
                      group.trackIds.cend(),
                      group.timingReferenceTrackId) == group.trackIds.cend())
        {
            error = "The timing reference must belong to its edit group.";
            return false;
        }
        if (std::any_of(group.protectedAnchorsSeconds.cbegin(),
                        group.protectedAnchorsSeconds.cend(),
                        [](double anchor)
                        {
                            return anchor < 0.0;
                        }))
        {
            error = "Protected edit anchors cannot be negative.";
            return false;
        }
    }
    return true;
}

SetReampRoutesCommand::SetReampRoutesCommand(std::vector<ReampRoute> before,
                                             std::vector<ReampRoute> after)
    : oldRoutes(std::move(before)),
      newRoutes(std::move(after))
{
}

juce::String SetReampRoutesCommand::name() const
{
    return "Change reamp routes";
}

bool SetReampRoutesCommand::perform(Project& project, juce::String& error)
{
    if (!validate(project, newRoutes, error))
        return false;

    auto candidate = project;
    candidate.reampRoutes = newRoutes;
    candidate.toneSnapshots.erase(
        std::remove_if(
            candidate.toneSnapshots.begin(),
            candidate.toneSnapshots.end(),
            [&candidate](const auto& snapshot)
            {
                return std::none_of(
                    candidate.reampRoutes.cbegin(),
                    candidate.reampRoutes.cend(),
                    [&snapshot](const auto& route)
                    {
                        return route.id == snapshot.reampRouteId;
                    });
            }),
        candidate.toneSnapshots.end());
    for (auto& route : candidate.reampRoutes)
    {
        const auto active = std::find_if(
            candidate.toneSnapshots.cbegin(),
            candidate.toneSnapshots.cend(),
            [&route](const auto& snapshot)
            {
                return snapshot.id == route.activeSnapshotId
                    && snapshot.reampRouteId == route.id;
            });
        if (active == candidate.toneSnapshots.cend())
            route.activeSnapshotId.clear();
    }

    juce::String validationError;
    if (!Project::fromVar(candidate.toVar(), validationError).has_value())
    {
        error = "Reamp route edit would invalidate the project: "
            + validationError;
        return false;
    }
    if (!capturedOldSnapshots)
    {
        oldToneSnapshots = project.toneSnapshots;
        capturedOldSnapshots = true;
    }
    project.reampRoutes = std::move(candidate.reampRoutes);
    project.toneSnapshots = std::move(candidate.toneSnapshots);
    return true;
}

void SetReampRoutesCommand::undo(Project& project)
{
    project.reampRoutes = oldRoutes;
    project.toneSnapshots = oldToneSnapshots;
}

bool SetReampRoutesCommand::validate(const Project& project,
                                     const std::vector<ReampRoute>& routes,
                                     juce::String& error)
{
    std::vector<juce::String> returnTracks;
    for (const auto& route : routes)
    {
        const auto* source = project.findTrack(route.sourceTrackId);
        const auto* returnTrack = project.findTrack(route.returnTrackId);
        if (route.id.isEmpty()
            || route.name.trim().isEmpty()
            || source == nullptr
            || returnTrack == nullptr
            || source->type != TrackType::audio
            || returnTrack->type != TrackType::audio
            || source->parentTrackId.isNotEmpty()
            || returnTrack->parentTrackId.isNotEmpty()
            || source->id == returnTrack->id
            || route.outputChannel < 0
            || route.inputChannel < 0
            || route.latencySamples < 0
            || std::find(returnTracks.cbegin(),
                         returnTracks.cend(),
                         route.returnTrackId) != returnTracks.cend())
        {
            error = "Reamp routes need unique audio returns and valid hardware channels.";
            return false;
        }
        returnTracks.push_back(route.returnTrackId);
    }
    return true;
}

ProjectTransportState ProjectTransportState::fromProject(const Project& project)
{
    return {
        project.tempo,
        project.timeSignatureNumerator,
        project.timeSignatureDenominator,
        project.tempoChanges,
        project.meterChanges,
        project.metronomeEnabled,
        project.metronomeSubdivision,
        project.metronomeOutputChannel,
        project.metronomeLevel,
        project.metronomeAccentLevel,
        project.punchEnabled,
        project.punchInSeconds,
        project.punchOutSeconds,
        project.countInBars,
        project.preRollSeconds,
        project.postRollSeconds,
        project.loopEnabled,
        project.loopStartSeconds,
        project.loopEndSeconds
    };
}

SetProjectTransportCommand::SetProjectTransportCommand(ProjectTransportState before,
                                                       ProjectTransportState after)
    : oldState(std::move(before)),
      newState(std::move(after))
{
}

juce::String SetProjectTransportCommand::name() const
{
    return "Change transport settings";
}

bool SetProjectTransportCommand::perform(Project& project, juce::String& error)
{
    auto candidate = project;
    apply(candidate, newState);
    if (!candidate.validateTransport(error))
        return false;

    apply(project, newState);
    return true;
}

void SetProjectTransportCommand::undo(Project& project)
{
    apply(project, oldState);
}

void SetProjectTransportCommand::apply(Project& project,
                                       const ProjectTransportState& state)
{
    project.tempo = state.tempo;
    project.timeSignatureNumerator = state.timeSignatureNumerator;
    project.timeSignatureDenominator = state.timeSignatureDenominator;
    project.tempoChanges = state.tempoChanges;
    project.meterChanges = state.meterChanges;
    project.metronomeEnabled = state.metronomeEnabled;
    project.metronomeSubdivision = state.metronomeSubdivision;
    project.metronomeOutputChannel = state.metronomeOutputChannel;
    project.metronomeLevel = state.metronomeLevel;
    project.metronomeAccentLevel = state.metronomeAccentLevel;
    project.punchEnabled = state.punchEnabled;
    project.punchInSeconds = state.punchInSeconds;
    project.punchOutSeconds = state.punchOutSeconds;
    project.countInBars = state.countInBars;
    project.preRollSeconds = state.preRollSeconds;
    project.postRollSeconds = state.postRollSeconds;
    project.loopEnabled = state.loopEnabled;
    project.loopStartSeconds = state.loopStartSeconds;
    project.loopEndSeconds = state.loopEndSeconds;
}

SetMasteringAlbumCommand::SetMasteringAlbumCommand(
    MasteringAlbum before,
    MasteringAlbum after)
    : oldState(std::move(before)),
      newState(std::move(after))
{
}

juce::String SetMasteringAlbumCommand::name() const
{
    return "Edit mastering album";
}

bool SetMasteringAlbumCommand::perform(
    Project& project,
    juce::String& error)
{
    if (!MasteringAlbum::fromVar(newState.toVar(), error).has_value())
        return false;
    project.mastering = newState;
    return true;
}

void SetMasteringAlbumCommand::undo(Project& project)
{
    project.mastering = oldState;
}

TrackMixState TrackMixState::fromTrack(const Track& track)
{
    return {
        track.volumeDecibels,
        track.pan,
        track.muted,
        track.solo,
        track.armed,
        track.inputChannel,
        track.stereoInput,
        track.inputMonitoring,
        track.versionsCollapsed,
        track.colour
    };
}

TrackRoutingState TrackRoutingState::fromTrack(const Track& track)
{
    return {
        track.folderTrackId,
        track.controlledTrackIds,
        track.channelLayout,
        track.polarityInverted,
        track.soloSafe,
        track.hardwareOutputChannel,
        track.controlRoomDimDecibels,
        track.controlRoomDimmed,
        track.controlRoomMono
    };
}

SetTrackRoutingStateCommand::SetTrackRoutingStateCommand(
    juce::String trackToChange,
    TrackRoutingState before,
    TrackRoutingState after)
    : trackId(std::move(trackToChange)),
      oldState(std::move(before)),
      newState(std::move(after))
{
}

juce::String SetTrackRoutingStateCommand::name() const
{
    return "Change track routing settings";
}

bool SetTrackRoutingStateCommand::perform(Project& project,
                                          juce::String& error)
{
    if (!editableTrack(project, trackId, error))
        return false;
    auto* track = project.findTrack(trackId);
    if (track == nullptr)
    {
        error = "The track to change no longer exists.";
        return false;
    }

    apply(*track, newState);
    if (!project.validateRoutingGraph(error))
    {
        apply(*track, oldState);
        return false;
    }
    return true;
}

void SetTrackRoutingStateCommand::undo(Project& project)
{
    if (auto* track = project.findTrack(trackId))
        apply(*track, oldState);
}

void SetTrackRoutingStateCommand::apply(
    Track& track,
    const TrackRoutingState& state)
{
    track.folderTrackId = state.folderTrackId;
    track.controlledTrackIds = state.controlledTrackIds;
    track.channelLayout = state.channelLayout;
    track.polarityInverted = state.polarityInverted;
    track.soloSafe = state.soloSafe;
    track.hardwareOutputChannel = state.hardwareOutputChannel;
    track.controlRoomDimDecibels = state.controlRoomDimDecibels;
    track.controlRoomDimmed = state.controlRoomDimmed;
    track.controlRoomMono = state.controlRoomMono;
}

SetAutomationLaneCommand::SetAutomationLaneCommand(
    AutomationLane before,
    AutomationLane after)
    : oldLane(std::move(before)),
      newLane(std::move(after))
{
}

juce::String SetAutomationLaneCommand::name() const
{
    return "Change automation lane";
}

bool SetAutomationLaneCommand::perform(Project& project,
                                       juce::String& error)
{
    if (oldLane.id != newLane.id)
    {
        error = "Automation lane updates cannot change IDs.";
        return false;
    }
    juce::String validationError;
    if (!AutomationLane::fromVar(
            newLane.toVar(),
            validationError)
             .has_value()
        || !validateAutomationTarget(
            project,
            newLane.target,
            validationError))
    {
        error = validationError;
        return false;
    }
    const auto lane = std::find_if(
        project.automationLanes.begin(),
        project.automationLanes.end(),
        [this](const auto& candidate)
        {
            return candidate.id == newLane.id;
        });
    if (lane == project.automationLanes.end())
    {
        error = "The automation lane no longer exists.";
        return false;
    }
    if (std::any_of(
            project.automationLanes.cbegin(),
            project.automationLanes.cend(),
            [this](const auto& candidate)
            {
                return candidate.id != newLane.id
                    && candidate.target == newLane.target;
            }))
    {
        error = "An automation lane for the same target already exists.";
        return false;
    }
    *lane = newLane;
    return true;
}

void SetAutomationLaneCommand::undo(Project& project)
{
    const auto lane = std::find_if(
        project.automationLanes.begin(),
        project.automationLanes.end(),
        [this](const auto& candidate)
        {
            return candidate.id == oldLane.id;
        });
    if (lane != project.automationLanes.end())
        *lane = oldLane;
}

AddAutomationLaneCommand::AddAutomationLaneCommand(
    AutomationLane laneToAdd)
    : lane(std::move(laneToAdd))
{
}

juce::String AddAutomationLaneCommand::name() const
{
    return "Add automation lane";
}

bool AddAutomationLaneCommand::perform(Project& project,
                                       juce::String& error)
{
    if (std::any_of(
            project.automationLanes.cbegin(),
            project.automationLanes.cend(),
            [this](const auto& candidate)
            {
                return candidate.id == lane.id
                    || candidate.target == lane.target;
            }))
    {
        error = "An automation lane with the same ID or target already exists.";
        return false;
    }
    juce::String validationError;
    if (!AutomationLane::fromVar(lane.toVar(), validationError).has_value()
        || !validateAutomationTarget(
            project,
            lane.target,
            validationError))
    {
        error = validationError.isNotEmpty()
            ? validationError
            : "The automation target is unavailable.";
        return false;
    }
    insertionIndex = std::min(
        insertionIndex,
        project.automationLanes.size());
    if (insertionIndex == 0 && !project.automationLanes.empty())
        insertionIndex = project.automationLanes.size();
    project.automationLanes.insert(
        project.automationLanes.begin()
            + static_cast<std::ptrdiff_t>(insertionIndex),
        lane);
    return true;
}

void AddAutomationLaneCommand::undo(Project& project)
{
    project.automationLanes.erase(
        std::remove_if(
            project.automationLanes.begin(),
            project.automationLanes.end(),
            [this](const auto& candidate)
            {
                return candidate.id == lane.id;
            }),
        project.automationLanes.end());
}

RemoveAutomationLaneCommand::RemoveAutomationLaneCommand(
    juce::String laneToRemove)
    : laneId(std::move(laneToRemove))
{
}

juce::String RemoveAutomationLaneCommand::name() const
{
    return "Remove automation lane";
}

bool RemoveAutomationLaneCommand::perform(Project& project,
                                          juce::String& error)
{
    const auto lane = std::find_if(
        project.automationLanes.begin(),
        project.automationLanes.end(),
        [this](const auto& candidate)
        {
            return candidate.id == laneId;
        });
    if (lane == project.automationLanes.end())
    {
        error = "The automation lane no longer exists.";
        return false;
    }
    if (!capturedOriginal)
    {
        removalIndex = static_cast<std::size_t>(
            std::distance(project.automationLanes.begin(), lane));
        removedLane = *lane;
        capturedOriginal = true;
    }
    project.automationLanes.erase(lane);
    return true;
}

void RemoveAutomationLaneCommand::undo(Project& project)
{
    const auto index = std::min(
        removalIndex,
        project.automationLanes.size());
    project.automationLanes.insert(
        project.automationLanes.begin()
            + static_cast<std::ptrdiff_t>(index),
        removedLane);
}

SetTrackAutomationModeCommand::SetTrackAutomationModeCommand(
    juce::String trackToChange,
    AutomationMode mode,
    bool armed)
    : trackId(std::move(trackToChange)),
      newMode(mode),
      newArmed(armed)
{
}

juce::String SetTrackAutomationModeCommand::name() const
{
    return "Change automation mode";
}

bool SetTrackAutomationModeCommand::perform(Project& project,
                                            juce::String& error)
{
    if (project.isTrackFrozen(trackId))
    {
        error = "Unfreeze the track before arming or recording automation.";
        return false;
    }
    auto* track = project.findTrack(trackId);
    if (track == nullptr)
    {
        error = "The automation track no longer exists.";
        return false;
    }
    if (!capturedOriginal)
    {
        oldMode = track->automationMode;
        oldArmed = track->automationArmed;
        capturedOriginal = true;
    }
    track->automationMode = newMode;
    track->automationArmed = newArmed;
    return true;
}

void SetTrackAutomationModeCommand::undo(Project& project)
{
    if (auto* track = project.findTrack(trackId))
    {
        track->automationMode = oldMode;
        track->automationArmed = oldArmed;
    }
}

SetTrackMixCommand::SetTrackMixCommand(juce::String trackToChange,
                                       TrackMixState before,
                                       TrackMixState after)
    : trackId(std::move(trackToChange)),
      oldState(before),
      newState(after)
{
}

juce::String SetTrackMixCommand::name() const
{
    return "Change track controls";
}

bool SetTrackMixCommand::perform(Project& project, juce::String& error)
{
    auto* track = project.findTrack(trackId);
    if (track == nullptr)
    {
        error = "The track to change no longer exists.";
        return false;
    }
    if (!project.isTrackMixEditable(trackId))
    {
        error = "Unfreeze the original before changing its track controls.";
        return false;
    }
    if (track->freezeSourceTrackId.isNotEmpty()
        && (newState.armed != track->armed || newState.inputChannel != track->inputChannel
            || newState.stereoInput != track->stereoInput || newState.inputMonitoring != track->inputMonitoring))
    {
        error = "Unfreeze the source before changing recording or live input on its render track.";
        return false;
    }

    apply(*track, newState);
    return true;
}

void SetTrackMixCommand::undo(Project& project)
{
    if (auto* track = project.findTrack(trackId))
        apply(*track, oldState);
}

void SetTrackMixCommand::apply(Track& track, const TrackMixState& state)
{
    track.volumeDecibels = state.volumeDecibels;
    track.pan = state.pan;
    track.muted = state.muted;
    track.solo = state.solo;
    track.armed = state.armed;
    track.inputChannel = state.inputChannel;
    track.stereoInput = state.stereoInput;
    track.inputMonitoring = state.inputMonitoring;
    track.versionsCollapsed = state.versionsCollapsed;
    track.colour = state.colour;
}

SetTrackOutputCommand::SetTrackOutputCommand(juce::String sourceTrackId,
                                             juce::String destinationTrackId)
    : trackId(std::move(sourceTrackId)),
      newOutputTrackId(std::move(destinationTrackId))
{
}

juce::String SetTrackOutputCommand::name() const
{
    return "Change track output";
}

bool SetTrackOutputCommand::perform(Project& project, juce::String& error)
{
    if (!editableTrack(project, trackId, error))
        return false;
    auto* track = project.findTrack(trackId);
    if (track == nullptr)
    {
        error = "The track to route no longer exists.";
        return false;
    }
    if (!project.validateTrackOutput(trackId, newOutputTrackId, error))
        return false;

    if (!capturedOriginal)
    {
        oldOutputTrackId = track->outputTrackId;
        const auto route = std::find_if(
            project.routingConnections.cbegin(),
            project.routingConnections.cend(),
            [this](const auto& connection)
            {
                return connection.kind == RouteKind::mainOutput
                    && connection.signalType == SignalType::audio
                    && connection.sourceTrackId == trackId;
            });
        if (route != project.routingConnections.cend())
            oldRoute = *route;
        newRoute = oldRoute.value_or(RoutingConnection {});
        newRoute.name = "Main output";
        newRoute.signalType = SignalType::audio;
        newRoute.kind = RouteKind::mainOutput;
        newRoute.tap = RouteTap::postFader;
        newRoute.sourceTrackId = trackId;
        newRoute.destination.type = RouteEndpointType::track;
        capturedOriginal = true;
    }

    newRoute.destination.trackId = newOutputTrackId.isNotEmpty()
        ? newOutputTrackId
        : project.masterTrackId();
    auto* route = project.findRoutingConnection(newRoute.id);
    if (route != nullptr)
        *route = newRoute;
    else
        project.routingConnections.push_back(newRoute);
    track->outputTrackId = newOutputTrackId;
    if (!project.validateRoutingGraph(error))
    {
        track->outputTrackId = oldOutputTrackId;
        project.routingConnections.erase(
            std::remove_if(
                project.routingConnections.begin(),
                project.routingConnections.end(),
                [this](const auto& connection)
                {
                    return connection.id == newRoute.id;
                }),
            project.routingConnections.end());
        if (oldRoute.has_value())
            project.routingConnections.push_back(*oldRoute);
        return false;
    }
    return true;
}

void SetTrackOutputCommand::undo(Project& project)
{
    if (auto* track = project.findTrack(trackId))
        track->outputTrackId = oldOutputTrackId;
    project.routingConnections.erase(
        std::remove_if(
            project.routingConnections.begin(),
            project.routingConnections.end(),
            [this](const auto& connection)
            {
                return connection.id == newRoute.id;
            }),
        project.routingConnections.end());
    if (oldRoute.has_value())
        project.routingConnections.push_back(*oldRoute);
}

AddRoutingConnectionCommand::AddRoutingConnectionCommand(
    RoutingConnection connectionToAdd)
    : connection(std::move(connectionToAdd))
{
}

juce::String AddRoutingConnectionCommand::name() const
{
    return "Add routing connection";
}

bool AddRoutingConnectionCommand::perform(Project& project, juce::String& error)
{
    if (project.findRoutingConnection(connection.id) != nullptr)
    {
        error = "A routing connection with the same ID already exists.";
        return false;
    }

    if (!capturedIndex)
    {
        insertionIndex = project.routingConnections.size();
        capturedIndex = true;
    }
    const auto index = std::min(insertionIndex,
                                project.routingConnections.size());
    project.routingConnections.insert(
        project.routingConnections.begin() + static_cast<std::ptrdiff_t>(index),
        connection);
    if (!project.validateRoutingGraph(error))
    {
        project.routingConnections.erase(
            project.routingConnections.begin() + static_cast<std::ptrdiff_t>(index));
        return false;
    }
    return true;
}

void AddRoutingConnectionCommand::undo(Project& project)
{
    project.routingConnections.erase(
        std::remove_if(
            project.routingConnections.begin(),
            project.routingConnections.end(),
            [this](const auto& candidate)
            {
                return candidate.id == connection.id;
            }),
        project.routingConnections.end());
}

UpdateRoutingConnectionCommand::UpdateRoutingConnectionCommand(
    RoutingConnection before,
    RoutingConnection after)
    : oldConnection(std::move(before)),
      newConnection(std::move(after))
{
}

juce::String UpdateRoutingConnectionCommand::name() const
{
    return "Change routing connection";
}

bool UpdateRoutingConnectionCommand::perform(Project& project,
                                             juce::String& error)
{
    if (oldConnection.id != newConnection.id)
    {
        error = "A routing connection update cannot change its ID.";
        return false;
    }

    auto* connection = project.findRoutingConnection(newConnection.id);
    if (connection == nullptr)
    {
        error = "The routing connection no longer exists.";
        return false;
    }

    const auto current = *connection;
    *connection = newConnection;
    if (!project.validateRoutingGraph(error))
    {
        *connection = current;
        return false;
    }
    return true;
}

void UpdateRoutingConnectionCommand::undo(Project& project)
{
    if (auto* connection = project.findRoutingConnection(oldConnection.id))
        *connection = oldConnection;
}

RemoveRoutingConnectionCommand::RemoveRoutingConnectionCommand(
    juce::String connectionToRemove)
    : connectionId(std::move(connectionToRemove))
{
}

juce::String RemoveRoutingConnectionCommand::name() const
{
    return "Remove routing connection";
}

bool RemoveRoutingConnectionCommand::perform(Project& project,
                                             juce::String& error)
{
    const auto iterator = std::find_if(
        project.routingConnections.begin(),
        project.routingConnections.end(),
        [this](const auto& connection)
        {
            return connection.id == connectionId;
        });
    if (iterator == project.routingConnections.end())
    {
        error = "The routing connection no longer exists.";
        return false;
    }

    if (!capturedOriginal)
    {
        removalIndex = static_cast<std::size_t>(
            std::distance(project.routingConnections.begin(), iterator));
        removedConnection = *iterator;
        for (std::size_t index = 0;
             index < project.automationLanes.size();
             ++index)
        {
            if (project.automationLanes[index].target.routeId == connectionId)
                removedAutomationLanes.emplace_back(
                    index,
                    project.automationLanes[index]);
        }
        capturedOriginal = true;
    }
    project.routingConnections.erase(iterator);
    project.automationLanes.erase(
        std::remove_if(
            project.automationLanes.begin(),
            project.automationLanes.end(),
            [this](const auto& lane)
            {
                return lane.target.routeId == connectionId;
            }),
        project.automationLanes.end());
    return true;
}

void RemoveRoutingConnectionCommand::undo(Project& project)
{
    const auto index = std::min(removalIndex,
                                project.routingConnections.size());
    project.routingConnections.insert(
        project.routingConnections.begin() + static_cast<std::ptrdiff_t>(index),
        removedConnection);
    for (const auto& [originalIndex, lane] : removedAutomationLanes)
    {
        const auto laneIndex = std::min(
            originalIndex,
            project.automationLanes.size());
        project.automationLanes.insert(
            project.automationLanes.begin()
                + static_cast<std::ptrdiff_t>(laneIndex),
            lane);
    }
}

SetPluginChainCommand::SetPluginChainCommand(
    juce::String destinationTrackId, std::vector<PluginInsert> inserts,
    juce::String commandDescription)
    : trackId(std::move(destinationTrackId)),
      description(std::move(commandDescription)),
      newInserts(std::move(inserts))
{
}

juce::String SetPluginChainCommand::name() const
{
    return description;
}

bool SetPluginChainCommand::perform(Project& project, juce::String& error)
{
    if (!editableTrack(project, trackId, error))
        return false;
    auto* track = project.findTrack(trackId);
    if (track == nullptr)
    {
        error = "The rack's track no longer exists.";
        return false;
    }
    for (const auto& insert : track->inserts)
    {
        if (PluginRack::find(newInserts, insert.id) == nullptr)
        {
            error = "Use Remove to delete an insert together with its routing and automation.";
            return false;
        }
    }
    auto candidate = project;
    candidate.findTrack(trackId)->inserts = newInserts;
    if (!candidate.validateRoutingGraph(error))
        return false;
    if (!capturedOriginal)
    {
        oldInserts = track->inserts;
        capturedOriginal = true;
    }
    track->inserts = newInserts;
    return true;
}

void SetPluginChainCommand::undo(Project& project)
{
    if (auto* track = project.findTrack(trackId))
        track->inserts = oldInserts;
}

AddPluginInsertCommand::AddPluginInsertCommand(juce::String destinationTrackId,
                                               PluginInsert insertToAdd)
    : trackId(std::move(destinationTrackId)),
      insert(std::move(insertToAdd))
{
}

juce::String AddPluginInsertCommand::name() const
{
    return "Add plugin insert";
}

bool AddPluginInsertCommand::perform(Project& project, juce::String& error)
{
    if (!editableTrack(project, trackId, error))
        return false;
    auto* track = project.findTrack(trackId);
    if (track == nullptr)
    {
        error = "The destination track no longer exists.";
        return false;
    }

    const auto duplicate = std::find_if(track->inserts.cbegin(), track->inserts.cend(), [this](const auto& candidate)
    {
        return candidate.id == insert.id;
    });
    if (duplicate != track->inserts.cend())
    {
        error = "A plugin insert with the same ID already exists.";
        return false;
    }
    auto candidate = project;
    candidate.findTrack(trackId)->inserts.insert(
        candidate.findTrack(trackId)->inserts.begin()
            + static_cast<std::ptrdiff_t>(
                capturedIndex ? std::min(insertionIndex, track->inserts.size())
                              : track->inserts.size()),
        insert);
    if (!candidate.validateRoutingGraph(error))
        return false;

    if (!capturedIndex)
    {
        insertionIndex = track->inserts.size();
        capturedIndex = true;
    }
    insertionIndex = std::min(insertionIndex, track->inserts.size());
    track->inserts.insert(track->inserts.begin() + static_cast<std::ptrdiff_t>(insertionIndex), insert);
    return true;
}

void AddPluginInsertCommand::undo(Project& project)
{
    if (auto* track = project.findTrack(trackId))
        track->inserts.erase(std::remove_if(track->inserts.begin(), track->inserts.end(), [this](const auto& candidate)
        {
            return candidate.id == insert.id;
        }), track->inserts.end());
}

RemovePluginInsertCommand::RemovePluginInsertCommand(juce::String sourceTrackId,
                                                     juce::String insertToRemove)
    : trackId(std::move(sourceTrackId)),
      insertId(std::move(insertToRemove))
{
}

juce::String RemovePluginInsertCommand::name() const
{
    return "Remove plugin insert";
}

bool RemovePluginInsertCommand::perform(Project& project, juce::String& error)
{
    if (!editableTrack(project, trackId, error))
        return false;
    auto* track = project.findTrack(trackId);
    if (track == nullptr)
    {
        error = "The source track no longer exists.";
        return false;
    }

    const auto iterator = std::find_if(track->inserts.begin(), track->inserts.end(), [this](const auto& candidate)
    {
        return candidate.id == insertId;
    });
    if (iterator == track->inserts.end())
    {
        error = "The plugin insert no longer exists.";
        return false;
    }

    std::vector<juce::String> removedIds;
    for (const auto& insert : track->inserts)
        if (PluginRack::contains(track->inserts, insertId, insert))
            removedIds.push_back(insert.id);
    const auto removesId = [&removedIds](const juce::String& id)
    {
        return std::find(removedIds.cbegin(), removedIds.cend(), id) != removedIds.cend();
    };
    const auto removesRoute = [&removesId](const RoutingConnection& connection)
    {
        return removesId(connection.sourceInsertId) || removesId(connection.destination.insertId);
    };
    std::vector<juce::String> removedRouteIds;
    for (const auto& connection : project.routingConnections)
        if (removesRoute(connection))
            removedRouteIds.push_back(connection.id);
    const auto removesLane = [&removesId, &removedRouteIds](const AutomationLane& lane)
    {
        return removesId(lane.target.insertId)
            || std::find(removedRouteIds.cbegin(), removedRouteIds.cend(), lane.target.routeId)
                != removedRouteIds.cend();
    };
    auto candidate = project;
    auto& candidateInserts = candidate.findTrack(trackId)->inserts;
    candidateInserts.erase(
        std::remove_if(candidateInserts.begin(), candidateInserts.end(),
                       [&removesId](const auto& insert) { return removesId(insert.id); }),
        candidateInserts.end());
    candidate.routingConnections.erase(
        std::remove_if(candidate.routingConnections.begin(), candidate.routingConnections.end(), removesRoute),
        candidate.routingConnections.end());
    candidate.automationLanes.erase(
        std::remove_if(candidate.automationLanes.begin(), candidate.automationLanes.end(), removesLane),
        candidate.automationLanes.end());
    if (!candidate.validateRoutingGraph(error))
        return false;

    if (!capturedOriginal)
    {
        for (std::size_t index = 0; index < track->inserts.size(); ++index)
            if (removesId(track->inserts[index].id))
                removedInserts.emplace_back(index, track->inserts[index]);
        for (std::size_t index = 0;
             index < project.automationLanes.size();
             ++index)
        {
            if (removesLane(project.automationLanes[index]))
                removedAutomationLanes.emplace_back(
                    index,
                    project.automationLanes[index]);
        }
        for (std::size_t index = 0;
             index < project.routingConnections.size();
             ++index)
        {
            const auto& connection =
                project.routingConnections[index];
            if (removesRoute(connection))
            {
                removedRoutingConnections.emplace_back(
                    index,
                    connection);
            }
        }
        capturedOriginal = true;
    }
    track->inserts = std::move(candidateInserts);
    project.automationLanes = std::move(candidate.automationLanes);
    project.routingConnections = std::move(candidate.routingConnections);
    return true;
}

void RemovePluginInsertCommand::undo(Project& project)
{
    if (auto* track = project.findTrack(trackId))
    {
        for (const auto& [originalIndex, insert] : removedInserts)
        {
            const auto index = std::min(originalIndex, track->inserts.size());
            track->inserts.insert(track->inserts.begin() + static_cast<std::ptrdiff_t>(index), insert);
        }
    }
    for (const auto& [originalIndex, lane] : removedAutomationLanes)
    {
        const auto index = std::min(
            originalIndex,
            project.automationLanes.size());
        project.automationLanes.insert(
            project.automationLanes.begin()
                + static_cast<std::ptrdiff_t>(index),
            lane);
    }
    for (const auto& [originalIndex, connection] :
         removedRoutingConnections)
    {
        const auto index = std::min(
            originalIndex,
            project.routingConnections.size());
        project.routingConnections.insert(
            project.routingConnections.begin()
                + static_cast<std::ptrdiff_t>(index),
            connection);
    }
}

ReplacePluginInsertCommand::ReplacePluginInsertCommand(
    juce::String sourceTrackId,
    juce::String insertToReplace,
    PluginInsert replacement)
    : trackId(std::move(sourceTrackId)),
      insertId(std::move(insertToReplace)),
      newInsert(std::move(replacement))
{
}

juce::String ReplacePluginInsertCommand::name() const
{
    return "Replace plugin insert";
}

bool ReplacePluginInsertCommand::perform(Project& project,
                                         juce::String& error)
{
    if (!editableTrack(project, trackId, error))
        return false;
    auto* insert = find(project);
    if (insert == nullptr)
    {
        error = "The plugin insert to replace no longer exists.";
        return false;
    }
    if (insert->isContainer() || newInsert.isContainer()
        || newInsert.pluginIdentifier.isEmpty()
        || newInsert.name.trim().isEmpty())
    {
        error = "The replacement plugin is invalid.";
        return false;
    }
    if (newInsert.pluginIdentifier != insert->pluginIdentifier
        && std::any_of(
            project.routingConnections.cbegin(),
            project.routingConnections.cend(),
            [this](const auto& connection)
            {
                return connection.sourceInsertId == insertId;
            }))
    {
        error =
            "Remove processor-output routes before replacing their source insert.";
        return false;
    }

    if (!capturedOriginal)
    {
        oldInsert = *insert;
        newInsert.id = oldInsert.id;
        newInsert.stateFile = oldInsert.stateFile;
        newInsert.stateHash = oldInsert.stateHash;
        newInsert.bypassed = oldInsert.bypassed;
        newInsert.containerId = oldInsert.containerId;
        newInsert.gainDecibels = oldInsert.gainDecibels;
        newInsert.bridgeMode = oldInsert.bridgeMode;
        newInsert.recoveryDisabled = false;
        newInsert.missing = false;
        capturedOriginal = true;
    }
    *insert = newInsert;
    return true;
}

void ReplacePluginInsertCommand::undo(Project& project)
{
    if (auto* insert = find(project))
        *insert = oldInsert;
}

PluginInsert* ReplacePluginInsertCommand::find(Project& project) const
{
    auto* track = project.findTrack(trackId);
    if (track == nullptr)
        return nullptr;
    const auto iterator = std::find_if(
        track->inserts.begin(),
        track->inserts.end(),
        [this](const auto& candidate)
        {
            return candidate.id == insertId;
        });
    return iterator == track->inserts.end() ? nullptr : &*iterator;
}

SetPluginBypassCommand::SetPluginBypassCommand(juce::String sourceTrackId,
                                               juce::String insertToChange,
                                               bool shouldBeBypassed)
    : trackId(std::move(sourceTrackId)),
      insertId(std::move(insertToChange)),
      newBypassed(shouldBeBypassed)
{
}

juce::String SetPluginBypassCommand::name() const
{
    return newBypassed ? "Bypass plugin insert" : "Enable plugin insert";
}

bool SetPluginBypassCommand::perform(Project& project, juce::String& error)
{
    if (!editableTrack(project, trackId, error))
        return false;
    auto* insert = find(project);
    if (insert == nullptr)
    {
        error = "The plugin insert no longer exists.";
        return false;
    }

    if (!capturedOriginal)
    {
        oldBypassed = insert->bypassed;
        capturedOriginal = true;
    }
    insert->bypassed = newBypassed;
    return true;
}

void SetPluginBypassCommand::undo(Project& project)
{
    if (auto* insert = find(project))
        insert->bypassed = oldBypassed;
}

PluginInsert* SetPluginBypassCommand::find(Project& project) const
{
    auto* track = project.findTrack(trackId);
    if (track == nullptr)
        return nullptr;

    const auto iterator = std::find_if(track->inserts.begin(), track->inserts.end(), [this](const auto& candidate)
    {
        return candidate.id == insertId;
    });
    return iterator == track->inserts.end() ? nullptr : &*iterator;
}

SetPluginBridgeModeCommand::SetPluginBridgeModeCommand(
    juce::String sourceTrackId,
    juce::String insertToChange,
    PluginBridgeMode mode)
    : trackId(std::move(sourceTrackId)),
      insertId(std::move(insertToChange)),
      newMode(mode)
{
}

juce::String SetPluginBridgeModeCommand::name() const
{
    return "Change plugin isolation mode";
}

bool SetPluginBridgeModeCommand::perform(Project& project,
                                         juce::String& error)
{
    if (!editableTrack(project, trackId, error))
        return false;
    auto* insert = find(project);
    if (insert == nullptr)
    {
        error = "The plugin insert no longer exists.";
        return false;
    }
    if (insert->isContainer())
    {
        error = "Native racks do not use plugin isolation modes.";
        return false;
    }
    if (newMode == PluginBridgeMode::araCompatibility
        && !insert->araCapable)
    {
        error = "This plugin does not advertise an ARA extension.";
        return false;
    }
    if (insert->bundledDevice
        && newMode != PluginBridgeMode::trustedInProcess)
    {
        error = "Bundled devices run in the trusted Studio Duo DSP process.";
        return false;
    }

    if (!capturedOriginal)
    {
        oldMode = insert->bridgeMode;
        oldRecoveryDisabled = insert->recoveryDisabled;
        capturedOriginal = true;
    }
    insert->bridgeMode = newMode;
    insert->recoveryDisabled = false;
    return true;
}

void SetPluginBridgeModeCommand::undo(Project& project)
{
    if (auto* insert = find(project))
    {
        insert->bridgeMode = oldMode;
        insert->recoveryDisabled = oldRecoveryDisabled;
    }
}

PluginInsert* SetPluginBridgeModeCommand::find(Project& project) const
{
    auto* track = project.findTrack(trackId);
    if (track == nullptr)
        return nullptr;
    const auto iterator = std::find_if(
        track->inserts.begin(),
        track->inserts.end(),
        [this](const auto& candidate)
        {
            return candidate.id == insertId;
        });
    return iterator == track->inserts.end() ? nullptr : &*iterator;
}

RemoveTrackCommand::RemoveTrackCommand(juce::String trackToRemove)
    : trackId(std::move(trackToRemove))
{
}

juce::String RemoveTrackCommand::name() const
{
    return "Remove track";
}

bool RemoveTrackCommand::perform(Project& project, juce::String& error)
{
    if (const auto* track = project.findTrack(trackId); track != nullptr)
    {
        const auto* source = project.findTrack(track->freezeSourceTrackId);
        if (track->frozenTrackId.isNotEmpty() || (source != nullptr && source->frozenTrackId == trackId))
        {
            error = "Unfreeze the track before deleting its original or rendered track.";
            return false;
        }
    }
    if (!capturedOriginal)
    {
        const auto iterator = std::find_if(project.tracks.begin(),
                                           project.tracks.end(),
                                           [this](const auto& candidate)
        {
            return candidate.id == trackId;
        });
        if (iterator == project.tracks.end())
        {
            error = "The track to remove no longer exists.";
            return false;
        }
        if (iterator->type == TrackType::master)
        {
            error = "The master track cannot be removed.";
            return false;
        }
        if (iterator->parentTrackId.isNotEmpty())
        {
            affectedParentId = iterator->parentTrackId;
            if (const auto* parent = project.findTrack(affectedParentId))
            {
                oldActiveTakeId = parent->activeTakeTrackId;
                oldCompRegions = parent->compRegions;
            }
        }
        oldEditGroups = project.editGroups;
        oldReampRoutes = project.reampRoutes;
        oldRoutingConnections = project.routingConnections;
        oldAutomationLanes = project.automationLanes;
        oldToneSnapshots = project.toneSnapshots;
        oldMixerSnapshots = project.mixerSnapshots;
        for (const auto& candidate : project.tracks)
        {
            oldTrackOutputs.emplace_back(candidate.id, candidate.outputTrackId);
            oldTrackRoutingStates.emplace_back(
                candidate.id,
                TrackRoutingState::fromTrack(candidate));
        }

        std::vector<juce::String> rootIdsToRemove;
        if (iterator->parentTrackId.isEmpty())
        {
            rootIdsToRemove.push_back(iterator->id);
            for (auto addedRoute = true; addedRoute;)
            {
                addedRoute = false;
                for (const auto& route : project.reampRoutes)
                {
                    if (!route.ownsReturnTrack
                        || std::find(rootIdsToRemove.cbegin(),
                                     rootIdsToRemove.cend(),
                                     route.sourceTrackId) == rootIdsToRemove.cend()
                        || std::find(rootIdsToRemove.cbegin(),
                                     rootIdsToRemove.cend(),
                                     route.returnTrackId) != rootIdsToRemove.cend())
                        continue;
                    rootIdsToRemove.push_back(route.returnTrackId);
                    addedRoute = true;
                }
            }
        }

        for (std::size_t index = 0; index < project.tracks.size(); ++index)
        {
            const auto& candidate = project.tracks[index];
            if ((iterator->parentTrackId.isNotEmpty() && candidate.id == trackId)
                || (iterator->parentTrackId.isEmpty()
                    && (std::find(rootIdsToRemove.cbegin(),
                                  rootIdsToRemove.cend(),
                                  candidate.id) != rootIdsToRemove.cend()
                        || std::find(rootIdsToRemove.cbegin(),
                                     rootIdsToRemove.cend(),
                                     candidate.parentTrackId) != rootIdsToRemove.cend())))
                removedTracks.emplace_back(index, candidate);
        }
        capturedOriginal = true;
    }

    const auto oldSize = project.tracks.size();
    project.tracks.erase(std::remove_if(project.tracks.begin(),
                                        project.tracks.end(),
                                        [this](const auto& candidate)
    {
        return std::any_of(removedTracks.cbegin(),
                           removedTracks.cend(),
                           [&candidate](const auto& removed)
        {
            return removed.second.id == candidate.id;
        });
    }), project.tracks.end());

    if (project.tracks.size() == oldSize)
    {
        error = "The track group to remove no longer exists.";
        return false;
    }
    if (auto* parent = project.findTrack(affectedParentId))
    {
        if (parent->activeTakeTrackId == trackId)
            parent->activeTakeTrackId.clear();
        parent->compRegions.erase(
            std::remove_if(parent->compRegions.begin(),
                           parent->compRegions.end(),
                           [this](const auto& region)
                           {
                               return region.sourceTrackId == trackId;
                           }),
            parent->compRegions.end());
    }
    for (auto& group : project.editGroups)
    {
        group.trackIds.erase(
            std::remove_if(group.trackIds.begin(),
                           group.trackIds.end(),
                           [this](const auto& candidateId)
                           {
                               return std::any_of(
                                   removedTracks.cbegin(),
                                   removedTracks.cend(),
                                   [&candidateId](const auto& removed)
                                   {
                                       return removed.second.id == candidateId;
                                   });
                           }),
            group.trackIds.end());
        if (std::find(group.trackIds.cbegin(),
                      group.trackIds.cend(),
                      group.timingReferenceTrackId) == group.trackIds.cend()
            && !group.trackIds.empty())
            group.timingReferenceTrackId = group.trackIds.front();
    }
    project.editGroups.erase(
        std::remove_if(project.editGroups.begin(),
                       project.editGroups.end(),
                       [](const auto& group)
                       {
                           return group.trackIds.size() < 2;
                       }),
        project.editGroups.end());
    project.reampRoutes.erase(
        std::remove_if(project.reampRoutes.begin(),
                       project.reampRoutes.end(),
                       [this](const auto& route)
                       {
                           return std::any_of(
                               removedTracks.cbegin(),
                               removedTracks.cend(),
                               [&route](const auto& removed)
                               {
                                   return removed.second.id == route.sourceTrackId
                                       || removed.second.id == route.returnTrackId;
                               });
                       }),
        project.reampRoutes.end());
    for (auto& candidate : project.tracks)
    {
        if (std::any_of(removedTracks.cbegin(),
                        removedTracks.cend(),
                        [&candidate](const auto& removed)
                        {
                            return removed.second.id == candidate.outputTrackId;
                        }))
            candidate.outputTrackId.clear();
        if (std::any_of(
                removedTracks.cbegin(),
                removedTracks.cend(),
                [&candidate](const auto& removed)
                {
                    return removed.second.id == candidate.folderTrackId;
                }))
            candidate.folderTrackId.clear();
        candidate.controlledTrackIds.erase(
            std::remove_if(
                candidate.controlledTrackIds.begin(),
                candidate.controlledTrackIds.end(),
                [this](const auto& controlledId)
                {
                    return std::any_of(
                        removedTracks.cbegin(),
                        removedTracks.cend(),
                        [&controlledId](const auto& removed)
                        {
                            return removed.second.id == controlledId;
                        });
                }),
            candidate.controlledTrackIds.end());
    }
    const auto removedTrack = [this](const juce::String& candidateId)
    {
        return std::any_of(
            removedTracks.cbegin(),
            removedTracks.cend(),
            [&candidateId](const auto& removed)
            {
                return removed.second.id == candidateId;
            });
    };
    const auto masterId = project.masterTrackId();
    for (auto iterator = project.routingConnections.begin();
         iterator != project.routingConnections.end();)
    {
        if (removedTrack(iterator->sourceTrackId))
        {
            iterator = project.routingConnections.erase(iterator);
            continue;
        }

        const auto destinationRemoved =
            (iterator->destination.type == RouteEndpointType::track
             || iterator->destination.type
                    == RouteEndpointType::pluginSidechain)
            && removedTrack(iterator->destination.trackId);
        if (!destinationRemoved)
        {
            ++iterator;
            continue;
        }

        if (iterator->kind == RouteKind::mainOutput
            && iterator->signalType == SignalType::audio)
        {
            iterator->destination.type = RouteEndpointType::track;
            iterator->destination.trackId = masterId;
            iterator->destination.insertId.clear();
            ++iterator;
        }
        else
        {
            iterator = project.routingConnections.erase(iterator);
        }
    }
    if (!project.validateRoutingGraph(error))
    {
        undo(project);
        return false;
    }
    project.automationLanes.erase(
        std::remove_if(
            project.automationLanes.begin(),
            project.automationLanes.end(),
            [&project, &removedTrack](const auto& lane)
            {
                return removedTrack(lane.target.trackId)
                    || (lane.target.routeId.isNotEmpty()
                        && project.findRoutingConnection(
                               lane.target.routeId) == nullptr);
            }),
        project.automationLanes.end());
    project.toneSnapshots.erase(
        std::remove_if(
            project.toneSnapshots.begin(),
            project.toneSnapshots.end(),
            [&project, &removedTrack](const auto& snapshot)
            {
                return removedTrack(snapshot.sourceTrackId)
                    || removedTrack(snapshot.returnTrackId)
                    || std::none_of(
                        project.reampRoutes.cbegin(),
                        project.reampRoutes.cend(),
                        [&snapshot](const auto& route)
                        {
                            return route.id == snapshot.reampRouteId;
                        });
            }),
        project.toneSnapshots.end());
    for (auto& snapshot : project.mixerSnapshots)
    {
        snapshot.tracks.erase(
            std::remove_if(
                snapshot.tracks.begin(),
                snapshot.tracks.end(),
                [&removedTrack](const auto& track)
                {
                    return removedTrack(track.trackId);
                }),
            snapshot.tracks.end());
    }
    project.mixerSnapshots.erase(
        std::remove_if(
            project.mixerSnapshots.begin(),
            project.mixerSnapshots.end(),
            [](const auto& snapshot)
            {
                return snapshot.tracks.empty();
            }),
        project.mixerSnapshots.end());
    return true;
}

void RemoveTrackCommand::undo(Project& project)
{
    for (const auto& [originalIndex, track] : removedTracks)
    {
        const auto index = std::min(originalIndex, project.tracks.size());
        project.tracks.insert(project.tracks.begin() + static_cast<std::ptrdiff_t>(index), track);
    }
    if (auto* parent = project.findTrack(affectedParentId))
    {
        parent->activeTakeTrackId = oldActiveTakeId;
        parent->compRegions = oldCompRegions;
    }
    project.editGroups = oldEditGroups;
    project.reampRoutes = oldReampRoutes;
    project.routingConnections = oldRoutingConnections;
    project.automationLanes = oldAutomationLanes;
    project.toneSnapshots = oldToneSnapshots;
    project.mixerSnapshots = oldMixerSnapshots;
    for (const auto& [restoredTrackId, outputTrackId] : oldTrackOutputs)
        if (auto* track = project.findTrack(restoredTrackId))
            track->outputTrackId = outputTrackId;
    for (const auto& [restoredTrackId, state] : oldTrackRoutingStates)
        if (auto* track = project.findTrack(restoredTrackId))
        {
            track->folderTrackId = state.folderTrackId;
            track->controlledTrackIds = state.controlledTrackIds;
            track->channelLayout = state.channelLayout;
            track->polarityInverted = state.polarityInverted;
            track->soloSafe = state.soloSafe;
            track->hardwareOutputChannel = state.hardwareOutputChannel;
            track->controlRoomDimDecibels = state.controlRoomDimDecibels;
            track->controlRoomDimmed = state.controlRoomDimmed;
            track->controlRoomMono = state.controlRoomMono;
        }
}

DuplicateTrackCommand::DuplicateTrackCommand(juce::String trackToDuplicate)
    : sourceTrackId(std::move(trackToDuplicate))
{
}

juce::String DuplicateTrackCommand::name() const
{
    return "Duplicate track";
}

bool DuplicateTrackCommand::perform(Project& project, juce::String& error)
{
    if (!editableTrack(project, sourceTrackId, error))
        return false;
    if (!createdDuplicate)
    {
        const auto* source = project.findTrack(sourceTrackId);
        if (source == nullptr)
        {
            error = "The track to duplicate no longer exists.";
            return false;
        }
        if (source->type == TrackType::master)
        {
            error = "The master track cannot be duplicated.";
            return false;
        }

        std::vector<juce::String> rootIds;
        if (source->parentTrackId.isEmpty())
        {
            rootIds.push_back(source->id);
            for (auto addedRoute = true; addedRoute;)
            {
                addedRoute = false;
                for (const auto& route : project.reampRoutes)
                {
                    if (!route.ownsReturnTrack)
                        continue;
                    const auto sourceIncluded = std::find(
                        rootIds.cbegin(),
                        rootIds.cend(),
                        route.sourceTrackId) != rootIds.cend();
                    const auto returnIncluded = std::find(
                        rootIds.cbegin(),
                        rootIds.cend(),
                        route.returnTrackId) != rootIds.cend();
                    if (sourceIncluded && !returnIncluded)
                    {
                        rootIds.push_back(route.returnTrackId);
                        addedRoute = true;
                    }
                }
            }
        }

        std::vector<Track> sourceTracks;
        std::vector<std::pair<juce::String, juce::String>> idMap;
        std::vector<std::pair<juce::String, juce::String>> insertIdMap;
        std::vector<std::pair<juce::String, juce::String>> routeIdMap;
        std::vector<std::pair<juce::String, juce::String>> reampRouteIdMap;
        std::vector<juce::String> sendReturnTemplateIds;
        auto maximumSourceIndex = std::size_t { 0 };
        for (std::size_t index = 0; index < project.tracks.size(); ++index)
        {
            const auto& candidate = project.tracks[index];
            const auto include = source->parentTrackId.isNotEmpty()
                ? candidate.id == source->id
                : std::find(rootIds.cbegin(),
                            rootIds.cend(),
                            candidate.id) != rootIds.cend()
                    || std::find(rootIds.cbegin(),
                                 rootIds.cend(),
                                 candidate.parentTrackId) != rootIds.cend();
            if (!include)
                continue;

            sourceTracks.push_back(candidate);
            idMap.emplace_back(candidate.id, juce::Uuid().toString());
            maximumSourceIndex = std::max(maximumSourceIndex, index);
        }
        if (source->parentTrackId.isEmpty())
        {
            for (const auto& route : project.reampRoutes)
            {
                if (route.ownsReturnTrack
                    || std::find(rootIds.cbegin(),
                                 rootIds.cend(),
                                 route.sourceTrackId) == rootIds.cend()
                    || std::any_of(idMap.cbegin(),
                                   idMap.cend(),
                                   [&route](const auto& pair)
                                   {
                                       return pair.first == route.returnTrackId;
                                   }))
                    continue;

                const auto* returnTrack = project.findTrack(route.returnTrackId);
                if (returnTrack == nullptr
                    || returnTrack->parentTrackId.isNotEmpty()
                    || returnTrack->type == TrackType::master)
                    continue;
                sourceTracks.push_back(*returnTrack);
                idMap.emplace_back(returnTrack->id, juce::Uuid().toString());
                sendReturnTemplateIds.push_back(returnTrack->id);
                const auto returnIterator = std::find_if(
                    project.tracks.cbegin(),
                    project.tracks.cend(),
                    [returnTrack](const auto& candidate)
                    {
                        return candidate.id == returnTrack->id;
                    });
                maximumSourceIndex = std::max(
                    maximumSourceIndex,
                    static_cast<std::size_t>(
                        std::distance(project.tracks.cbegin(),
                                      returnIterator)));
            }
        }
        if (sourceTracks.empty())
        {
            error = "The track family to duplicate is unavailable.";
            return false;
        }

        const auto mappedId = [&idMap](const juce::String& originalId)
        {
            const auto mapping = std::find_if(
                idMap.cbegin(),
                idMap.cend(),
                [&originalId](const auto& pair)
                {
                    return pair.first == originalId;
                });
            return mapping != idMap.cend() ? mapping->second : originalId;
        };

        duplicatedTracks.reserve(sourceTracks.size());
        for (const auto& original : sourceTracks)
        {
            const auto sendReturnTemplate = std::find(
                sendReturnTemplateIds.cbegin(),
                sendReturnTemplateIds.cend(),
                original.id) != sendReturnTemplateIds.cend();
            auto duplicate = original;
            duplicate.id = mappedId(original.id);
            duplicate.armed = false;
            if (original.parentTrackId.isEmpty())
                duplicate.name = original.name
                    + (sendReturnTemplate ? " Send Return" : " Copy");
            else
                duplicate.parentTrackId = mappedId(original.parentTrackId);
            duplicate.outputTrackId = mappedId(original.outputTrackId);
            duplicate.folderTrackId = mappedId(original.folderTrackId);
            for (auto& controlledId : duplicate.controlledTrackIds)
                controlledId = mappedId(controlledId);
            if (sendReturnTemplate)
            {
                duplicate.clips.clear();
                duplicate.midiClips.clear();
                duplicate.activeTakeTrackId.clear();
                duplicate.compRegions.clear();
            }
            for (auto& clip : duplicate.clips)
                clip.id = juce::Uuid().toString();
            for (auto& clip : duplicate.midiClips)
                regenerateMidiClipIds(clip);
            for (auto& insert : duplicate.inserts)
            {
                const auto originalInsertId = insert.id;
                insert.id = juce::Uuid().toString();
                insertIdMap.emplace_back(originalInsertId, insert.id);
            }

            if (original.parentTrackId.isEmpty())
            {
                duplicate.activeTakeTrackId = original.activeTakeTrackId.isNotEmpty()
                    ? mappedId(original.activeTakeTrackId)
                    : juce::String();
                for (auto& region : duplicate.compRegions)
                {
                    region.id = juce::Uuid().toString();
                    region.sourceTrackId = mappedId(region.sourceTrackId);
                }
            }
            duplicatedTracks.push_back(std::move(duplicate));
        }

        if (source->parentTrackId.isNotEmpty())
        {
            auto& duplicate = duplicatedTracks.front();
            duplicate.parentTrackId = source->parentTrackId;
            duplicate.versionNumber = std::accumulate(
                project.tracks.cbegin(),
                project.tracks.cend(),
                0,
                [source](int maximum, const auto& candidate)
                {
                    return candidate.parentTrackId == source->parentTrackId
                        ? std::max(maximum, candidate.versionNumber)
                        : maximum;
                })
                + 1;
            duplicate.name = "v" + juce::String(duplicate.versionNumber);
            const auto lastSibling = std::find_if(
                project.tracks.crbegin(),
                project.tracks.crend(),
                [source](const auto& candidate)
                {
                    return candidate.parentTrackId == source->parentTrackId;
                });
            insertionIndex = lastSibling != project.tracks.crend()
                ? static_cast<std::size_t>(
                      std::distance(project.tracks.cbegin(),
                                    lastSibling.base()))
                : maximumSourceIndex + 1;
        }
        else
        {
            insertionIndex = maximumSourceIndex + 1;
        }

        duplicatedRootTrackId = mappedId(source->id);
        for (const auto& route : project.reampRoutes)
        {
            const auto returnMapped = mappedId(route.returnTrackId)
                != route.returnTrackId;
            if (!returnMapped)
                continue;

            auto duplicate = route;
            duplicate.id = juce::Uuid().toString();
            duplicate.name += " Copy";
            duplicate.sourceTrackId = mappedId(route.sourceTrackId);
            duplicate.returnTrackId = mappedId(route.returnTrackId);
            duplicate.ownsReturnTrack = true;
            reampRouteIdMap.emplace_back(route.id, duplicate.id);
            duplicatedRoutes.push_back(std::move(duplicate));
        }
        const auto mappedInsertId = [&insertIdMap](const juce::String& originalId)
        {
            const auto mapping = std::find_if(
                insertIdMap.cbegin(),
                insertIdMap.cend(),
                [&originalId](const auto& pair)
                {
                    return pair.first == originalId;
                });
            return mapping != insertIdMap.cend() ? mapping->second : originalId;
        };
        for (auto& track : duplicatedTracks)
            for (auto& insert : track.inserts)
                insert.containerId = mappedInsertId(insert.containerId);
        for (const auto& connection : project.routingConnections)
        {
            if (mappedId(connection.sourceTrackId) == connection.sourceTrackId)
                continue;

            auto duplicate = connection;
            duplicate.id = juce::Uuid().toString();
            duplicate.name += " Copy";
            duplicate.sourceTrackId = mappedId(connection.sourceTrackId);
            duplicate.destination.trackId = mappedId(
                connection.destination.trackId);
            duplicate.sourceInsertId = mappedInsertId(
                connection.sourceInsertId);
            duplicate.destination.insertId = mappedInsertId(
                connection.destination.insertId);
            routeIdMap.emplace_back(connection.id, duplicate.id);
            duplicatedConnections.push_back(std::move(duplicate));
        }
        const auto mappedRouteId = [&routeIdMap](
                                       const juce::String& originalId)
        {
            const auto mapping = std::find_if(
                routeIdMap.cbegin(),
                routeIdMap.cend(),
                [&originalId](const auto& pair)
                {
                    return pair.first == originalId;
                });
            return mapping != routeIdMap.cend()
                ? mapping->second
                : originalId;
        };
        for (const auto& lane : project.automationLanes)
        {
            if (mappedId(lane.target.trackId) == lane.target.trackId)
                continue;
            auto duplicate = lane;
            duplicate.id = juce::Uuid().toString();
            duplicate.name += " Copy";
            duplicate.target.trackId = mappedId(lane.target.trackId);
            duplicate.target.routeId = mappedRouteId(lane.target.routeId);
            duplicate.target.insertId = mappedInsertId(
                lane.target.insertId);
            for (auto& point : duplicate.points)
                point.id = juce::Uuid().toString();
            duplicatedAutomationLanes.push_back(std::move(duplicate));
        }
        for (const auto& snapshot : project.toneSnapshots)
        {
            const auto routeMapping = std::find_if(
                reampRouteIdMap.cbegin(),
                reampRouteIdMap.cend(),
                [&snapshot](const auto& mapping)
                {
                    return mapping.first == snapshot.reampRouteId;
                });
            if (routeMapping == reampRouteIdMap.cend())
                continue;
            auto duplicate = snapshot;
            duplicate.id = juce::Uuid().toString();
            duplicate.name += " Copy";
            duplicate.reampRouteId = routeMapping->second;
            duplicate.sourceTrackId = mappedId(snapshot.sourceTrackId);
            duplicate.returnTrackId = mappedId(snapshot.returnTrackId);
            duplicate.frozen = false;
            duplicate.frozenTrackId.clear();
            duplicate.renderFile.clear();
            duplicate.renderHash.clear();
            for (auto& insert : duplicate.inserts)
            {
                insert.id = mappedInsertId(insert.id);
                insert.containerId = mappedInsertId(insert.containerId);
            }
            duplicatedToneSnapshots.push_back(std::move(duplicate));
        }
        createdDuplicate = true;
    }

    if (std::any_of(duplicatedTracks.cbegin(),
                    duplicatedTracks.cend(),
                    [&project](const auto& track)
                    {
                        return project.findTrack(track.id) != nullptr;
                    }))
    {
        error = "A duplicated track already exists.";
        return false;
    }

    const auto index = std::min(insertionIndex, project.tracks.size());
    project.tracks.insert(project.tracks.begin() + static_cast<std::ptrdiff_t>(index),
                          duplicatedTracks.begin(),
                          duplicatedTracks.end());
    project.reampRoutes.insert(project.reampRoutes.end(),
                               duplicatedRoutes.begin(),
                               duplicatedRoutes.end());
    project.routingConnections.insert(project.routingConnections.end(),
                                      duplicatedConnections.begin(),
                                      duplicatedConnections.end());
    project.automationLanes.insert(
        project.automationLanes.end(),
        duplicatedAutomationLanes.begin(),
        duplicatedAutomationLanes.end());
    for (auto& snapshot : duplicatedToneSnapshots)
    {
        snapshot.sourceFingerprint =
            ReampSnapshotService::sourceFingerprint(
                project,
                snapshot.sourceTrackId);
        snapshot.chainFingerprint =
            ReampSnapshotService::chainFingerprint(
                project,
                snapshot.reampRouteId);
    }
    project.toneSnapshots.insert(
        project.toneSnapshots.end(),
        duplicatedToneSnapshots.begin(),
        duplicatedToneSnapshots.end());
    if (!project.validateRoutingGraph(error))
    {
        undo(project);
        return false;
    }
    return true;
}

void DuplicateTrackCommand::undo(Project& project)
{
    project.tracks.erase(std::remove_if(project.tracks.begin(),
                                        project.tracks.end(),
                                        [this](const auto& candidate)
    {
        return std::any_of(duplicatedTracks.cbegin(),
                           duplicatedTracks.cend(),
                           [&candidate](const auto& duplicate)
                           {
                               return candidate.id == duplicate.id;
                           });
    }), project.tracks.end());
    project.reampRoutes.erase(
        std::remove_if(project.reampRoutes.begin(),
                       project.reampRoutes.end(),
                       [this](const auto& candidate)
                       {
                           return std::any_of(
                               duplicatedRoutes.cbegin(),
                               duplicatedRoutes.cend(),
                               [&candidate](const auto& duplicate)
                               {
                                   return candidate.id == duplicate.id;
                               });
                       }),
        project.reampRoutes.end());
    project.routingConnections.erase(
        std::remove_if(
            project.routingConnections.begin(),
            project.routingConnections.end(),
            [this](const auto& candidate)
            {
                return std::any_of(
                    duplicatedConnections.cbegin(),
                    duplicatedConnections.cend(),
                    [&candidate](const auto& duplicate)
                    {
                        return candidate.id == duplicate.id;
                    });
            }),
        project.routingConnections.end());
    project.automationLanes.erase(
        std::remove_if(
            project.automationLanes.begin(),
            project.automationLanes.end(),
            [this](const auto& candidate)
            {
                return std::any_of(
                    duplicatedAutomationLanes.cbegin(),
                    duplicatedAutomationLanes.cend(),
                    [&candidate](const auto& duplicate)
                    {
                        return candidate.id == duplicate.id;
                    });
            }),
        project.automationLanes.end());
    project.toneSnapshots.erase(
        std::remove_if(
            project.toneSnapshots.begin(),
            project.toneSnapshots.end(),
            [this](const auto& candidate)
            {
                return std::any_of(
                    duplicatedToneSnapshots.cbegin(),
                    duplicatedToneSnapshots.cend(),
                    [&candidate](const auto& duplicate)
                    {
                        return candidate.id == duplicate.id;
                    });
            }),
        project.toneSnapshots.end());
}

const juce::String& DuplicateTrackCommand::duplicatedTrackId() const noexcept
{
    return duplicatedRootTrackId;
}

AddToneSnapshotCommand::AddToneSnapshotCommand(ToneSnapshot snapshotToAdd)
    : snapshot(std::move(snapshotToAdd))
{
}

juce::String AddToneSnapshotCommand::name() const
{
    return "Capture tone snapshot";
}

bool AddToneSnapshotCommand::perform(Project& project, juce::String& error)
{
    if (std::any_of(
            project.toneSnapshots.cbegin(),
            project.toneSnapshots.cend(),
            [this](const auto& candidate)
            {
                return candidate.id == snapshot.id;
            }))
    {
        error = "A tone snapshot with the same ID already exists.";
        return false;
    }
    if (!ToneSnapshot::fromVar(snapshot.toVar(), error).has_value())
        return false;
    project.toneSnapshots.push_back(snapshot);
    return true;
}

void AddToneSnapshotCommand::undo(Project& project)
{
    project.toneSnapshots.erase(
        std::remove_if(
            project.toneSnapshots.begin(),
            project.toneSnapshots.end(),
            [this](const auto& candidate)
            {
                return candidate.id == snapshot.id;
            }),
        project.toneSnapshots.end());
}

SetToneSnapshotsCommand::SetToneSnapshotsCommand(
    std::vector<ToneSnapshot> before,
    std::vector<ToneSnapshot> after)
    : oldSnapshots(std::move(before)),
      newSnapshots(std::move(after))
{
}

juce::String SetToneSnapshotsCommand::name() const
{
    return "Update tone snapshots";
}

bool SetToneSnapshotsCommand::perform(Project& project, juce::String& error)
{
    std::vector<juce::String> ids;
    for (const auto& snapshot : newSnapshots)
    {
        if (!ToneSnapshot::fromVar(snapshot.toVar(), error).has_value()
            || std::find(ids.cbegin(), ids.cend(), snapshot.id)
                != ids.cend())
        {
            if (error.isEmpty())
                error = "Tone snapshot IDs must be unique.";
            return false;
        }
        ids.push_back(snapshot.id);
    }
    project.toneSnapshots = newSnapshots;
    return true;
}

void SetToneSnapshotsCommand::undo(Project& project)
{
    project.toneSnapshots = oldSnapshots;
}

RecallToneSnapshotCommand::RecallToneSnapshotCommand(
    ToneSnapshot snapshotToRecall,
    ToneSnapshotRecallMode recallMode)
    : snapshot(std::move(snapshotToRecall)),
      mode(recallMode)
{
}

juce::String RecallToneSnapshotCommand::name() const
{
    return "Recall tone snapshot";
}

bool RecallToneSnapshotCommand::perform(Project& project, juce::String& error)
{
    if (!editableTrack(project, snapshot.returnTrackId, error))
        return false;
    auto* returnTrack = project.findTrack(snapshot.returnTrackId);
    const auto route = std::find_if(
        project.reampRoutes.begin(),
        project.reampRoutes.end(),
        [this](const auto& candidate)
        {
            return candidate.id == snapshot.reampRouteId;
        });
    if (returnTrack == nullptr || route == project.reampRoutes.end())
    {
        error = "The tone snapshot route is unavailable.";
        return false;
    }
    if (!capturedOriginal)
    {
        oldReturnTrack = *returnTrack;
        oldRoutes = project.routingConnections;
        oldAutomation = project.automationLanes;
        oldActiveSnapshotId = route->activeSnapshotId;
        capturedOriginal = true;
    }

    const auto automatedReturnVolume = std::any_of(
        snapshot.automation.cbegin(),
        snapshot.automation.cend(),
        [this](const auto& lane)
        {
            return lane.enabled
                && lane.target.trackId == snapshot.returnTrackId
                && lane.target.type
                    == AutomationTargetType::trackVolume;
        });
    returnTrack->volumeDecibels = juce::jlimit(
        -60.0f,
        12.0f,
        snapshot.returnVolumeDecibels
            + (mode == ToneSnapshotRecallMode::levelMatched
                   && !automatedReturnVolume
                   ? snapshot.comparisonGainDecibels
                   : 0.0f));
    returnTrack->pan = snapshot.returnPan;
    returnTrack->polarityInverted = snapshot.returnPolarityInverted;
    returnTrack->inserts = snapshot.inserts;
    const auto touches = [this](const RoutingConnection& connection)
    {
        return connection.sourceTrackId == snapshot.sourceTrackId
            || connection.sourceTrackId == snapshot.returnTrackId
            || connection.destination.trackId == snapshot.sourceTrackId
            || connection.destination.trackId == snapshot.returnTrackId;
    };
    project.routingConnections.erase(
        std::remove_if(
            project.routingConnections.begin(),
            project.routingConnections.end(),
            touches),
        project.routingConnections.end());
    project.routingConnections.insert(
        project.routingConnections.end(),
        snapshot.routes.begin(),
        snapshot.routes.end());
    project.automationLanes.erase(
        std::remove_if(
            project.automationLanes.begin(),
            project.automationLanes.end(),
            [this](const auto& lane)
            {
                return lane.target.trackId == snapshot.sourceTrackId
                    || lane.target.trackId == snapshot.returnTrackId;
            }),
        project.automationLanes.end());
    project.automationLanes.insert(
        project.automationLanes.end(),
        snapshot.automation.begin(),
        snapshot.automation.end());
    if (mode == ToneSnapshotRecallMode::levelMatched
        && automatedReturnVolume)
    {
        for (auto& lane : project.automationLanes)
        {
            if (lane.enabled
                && lane.target.trackId == snapshot.returnTrackId
                && lane.target.type
                    == AutomationTargetType::trackVolume)
            {
                lane.trimOffset +=
                    snapshot.comparisonGainDecibels / 72.0;
            }
        }
    }
    route->activeSnapshotId = snapshot.id;
    if (!project.validateRoutingGraph(error))
    {
        undo(project);
        return false;
    }
    return true;
}

void RecallToneSnapshotCommand::undo(Project& project)
{
    if (auto* returnTrack = project.findTrack(snapshot.returnTrackId))
        *returnTrack = oldReturnTrack;
    project.routingConnections = oldRoutes;
    project.automationLanes = oldAutomation;
    const auto route = std::find_if(
        project.reampRoutes.begin(),
        project.reampRoutes.end(),
        [this](const auto& candidate)
        {
            return candidate.id == snapshot.reampRouteId;
        });
    if (route != project.reampRoutes.end())
        route->activeSnapshotId = oldActiveSnapshotId;
}

AddMixerSnapshotCommand::AddMixerSnapshotCommand(
    MixerSnapshot snapshotToAdd)
    : snapshot(std::move(snapshotToAdd))
{
}

juce::String AddMixerSnapshotCommand::name() const
{
    return "Capture mixer snapshot";
}

bool AddMixerSnapshotCommand::perform(Project& project, juce::String& error)
{
    if (std::any_of(
            project.mixerSnapshots.cbegin(),
            project.mixerSnapshots.cend(),
            [this](const auto& candidate)
            {
                return candidate.id == snapshot.id;
            }))
    {
        error = "A mixer snapshot with the same ID already exists.";
        return false;
    }
    if (!MixerSnapshot::fromVar(snapshot.toVar(), error).has_value())
        return false;
    project.mixerSnapshots.push_back(snapshot);
    return true;
}

void AddMixerSnapshotCommand::undo(Project& project)
{
    project.mixerSnapshots.erase(
        std::remove_if(
            project.mixerSnapshots.begin(),
            project.mixerSnapshots.end(),
            [this](const auto& candidate)
            {
                return candidate.id == snapshot.id;
            }),
        project.mixerSnapshots.end());
}

AddRenderReportsCommand::AddRenderReportsCommand(
    std::vector<RenderReport> reportsToAdd)
    : reports(std::move(reportsToAdd))
{
}

juce::String AddRenderReportsCommand::name() const
{
    return "Add render reports";
}

bool AddRenderReportsCommand::perform(Project& project, juce::String& error)
{
    for (const auto& report : reports)
    {
        if (!RenderReport::fromVar(report.toVar(), error).has_value()
            || std::any_of(
                project.renderReports.cbegin(),
                project.renderReports.cend(),
                [&report](const auto& candidate)
                {
                    return candidate.id == report.id;
                }))
        {
            if (error.isEmpty())
                error = "Render report IDs must be unique.";
            return false;
        }
    }
    project.renderReports.insert(project.renderReports.end(),
                                 reports.begin(),
                                 reports.end());
    return true;
}

void AddRenderReportsCommand::undo(Project& project)
{
    project.renderReports.erase(
        std::remove_if(
            project.renderReports.begin(),
            project.renderReports.end(),
            [this](const auto& candidate)
            {
                return std::any_of(
                    reports.cbegin(),
                    reports.cend(),
                    [&candidate](const auto& report)
                    {
                        return report.id == candidate.id;
                    });
            }),
        project.renderReports.end());
}

RecallMixerSnapshotCommand::RecallMixerSnapshotCommand(
    MixerSnapshot snapshotToRecall)
    : snapshot(std::move(snapshotToRecall))
{
}

juce::String RecallMixerSnapshotCommand::name() const
{
    return "Recall mixer snapshot";
}

bool RecallMixerSnapshotCommand::perform(Project& project,
                                         juce::String& error)
{
    for (const auto& state : snapshot.tracks)
        if (!editableTrack(project, state.trackId, error))
            return false;
    if (!capturedOriginal)
    {
        for (const auto& state : snapshot.tracks)
        {
            const auto* track = project.findTrack(state.trackId);
            if (track == nullptr)
            {
                error = "A mixer snapshot track is unavailable.";
                return false;
            }
            oldTracks.push_back(*track);
        }
        oldRoutes = project.routingConnections;
        oldAutomation = project.automationLanes;
        capturedOriginal = true;
    }

    std::vector<juce::String> trackIds;
    for (const auto& state : snapshot.tracks)
    {
        auto* track = project.findTrack(state.trackId);
        if (track == nullptr)
        {
            error = "A mixer snapshot track is unavailable.";
            return false;
        }
        trackIds.push_back(track->id);
        track->volumeDecibels = state.volumeDecibels;
        track->pan = state.pan;
        track->muted = state.muted;
        track->solo = state.solo;
        track->soloSafe = state.soloSafe;
        track->polarityInverted = state.polarityInverted;
        track->channelLayout = state.channelLayout;
        track->folderTrackId = state.folderTrackId;
        track->controlledTrackIds = state.controlledTrackIds;
        track->inserts = state.inserts;
    }
    const auto touches = [&trackIds](const RoutingConnection& route)
    {
        return std::find(trackIds.cbegin(),
                         trackIds.cend(),
                         route.sourceTrackId) != trackIds.cend()
            || std::find(trackIds.cbegin(),
                         trackIds.cend(),
                         route.destination.trackId) != trackIds.cend();
    };
    project.routingConnections.erase(
        std::remove_if(
            project.routingConnections.begin(),
            project.routingConnections.end(),
            touches),
        project.routingConnections.end());
    project.routingConnections.insert(
        project.routingConnections.end(),
        snapshot.routes.begin(),
        snapshot.routes.end());
    project.automationLanes.erase(
        std::remove_if(
            project.automationLanes.begin(),
            project.automationLanes.end(),
            [&trackIds](const auto& lane)
            {
                return std::find(trackIds.cbegin(),
                                 trackIds.cend(),
                                 lane.target.trackId) != trackIds.cend();
            }),
        project.automationLanes.end());
    project.automationLanes.insert(
        project.automationLanes.end(),
        snapshot.automation.begin(),
        snapshot.automation.end());
    if (!project.validateRoutingGraph(error))
    {
        undo(project);
        return false;
    }
    return true;
}

void RecallMixerSnapshotCommand::undo(Project& project)
{
    for (const auto& oldTrack : oldTracks)
        if (auto* track = project.findTrack(oldTrack.id))
            *track = oldTrack;
    project.routingConnections = oldRoutes;
    project.automationLanes = oldAutomation;
}
}

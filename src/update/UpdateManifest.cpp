#include "UpdateManifest.h"

#include <algorithm>
#include <array>
#include <limits>

namespace studio
{
namespace
{
// The repository moves from mbianchidev to synctune-music. Accept exactly these
// two owners, so installed copies keep updating before and after the transfer.
constexpr std::array trustedRepositories {
    "mbianchidev/studio-duo",
    "synctune-music/studio-duo"
};

bool isTrustedReleasePath(
    const juce::String& path,
    const juce::String& suffix,
    bool exact)
{
    return std::any_of(
        trustedRepositories.begin(),
        trustedRepositories.end(),
        [&](const char* repository)
        {
            const auto expected = repository + ("/releases/" + suffix);
            return exact ? path == expected : path.startsWith(expected);
        });
}

bool numericValue(const juce::var& value)
{
    return value.isInt() || value.isInt64() || value.isDouble();
}

bool validSha256(const juce::String& value)
{
    return value.length() == 64
        && value.containsOnly("0123456789abcdefABCDEF");
}

std::optional<int> parseVersionPart(const juce::String& part)
{
    if (part.isEmpty()
        || !part.containsOnly("0123456789")
        || (part.length() > 1 && part.startsWithChar('0')))
        return std::nullopt;

    const auto value = part.getLargeIntValue();
    if (value < 0
        || value > static_cast<juce::int64>(
            std::numeric_limits<int>::max()))
        return std::nullopt;
    return static_cast<int>(value);
}

bool validReleaseNotesUrl(
    const juce::String& urlText,
    const juce::String& version)
{
    if (urlText.isEmpty())
        return true;

    const juce::URL url(urlText);
    return url.isWellFormed()
        && url.getScheme().equalsIgnoreCase("https")
        && url.getDomain().equalsIgnoreCase("github.com")
        && isTrustedReleasePath(
            url.getSubPath(false), "tag/v" + version, true);
}
}

UpdatePlatform currentUpdatePlatform()
{
#if JUCE_MAC
    return UpdatePlatform::macOS;
#elif JUCE_WINDOWS
    const auto installLocation = juce::WindowsRegistry::getValue(
        "HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion"
        "\\Uninstall\\{6B4141DC-39BF-429F-9D41-C21BDD63AE0E}_is1"
        "\\InstallLocation",
        {},
        juce::WindowsRegistry::WoW64_64bit)
        .trimCharactersAtEnd("\\/");
    const auto executableDirectory =
        juce::File::getSpecialLocation(
            juce::File::currentExecutableFile)
            .getParentDirectory()
            .getFullPathName()
            .trimCharactersAtEnd("\\/");
    return installLocation.isNotEmpty()
        && installLocation.equalsIgnoreCase(executableDirectory)
        ? UpdatePlatform::windowsInstaller
        : UpdatePlatform::windowsPortable;
#else
    return UpdatePlatform::unsupported;
#endif
}

juce::String updatePlatformName(UpdatePlatform platform)
{
    switch (platform)
    {
        case UpdatePlatform::macOS:
            return "macOS";
        case UpdatePlatform::windowsInstaller:
            return "Windows";
        case UpdatePlatform::windowsPortable:
            return "portable Windows";
        case UpdatePlatform::unsupported:
            return "unsupported";
    }
    return "unsupported";
}

juce::String expectedUpdateAssetFileName(
    UpdatePlatform platform,
    const juce::String& version)
{
    switch (platform)
    {
        case UpdatePlatform::macOS:
            return "Studio-Duo-" + version + "-macOS-universal.zip";
        case UpdatePlatform::windowsInstaller:
            return "Studio-Duo-" + version + "-Windows-x64-Setup.exe";
        case UpdatePlatform::windowsPortable:
        case UpdatePlatform::unsupported:
            return {};
    }
    return {};
}

std::optional<std::array<int, 3>> parseSemanticVersion(
    const juce::String& version)
{
    const auto firstDot = version.indexOfChar('.');
    const auto secondDot = version.indexOfChar(firstDot + 1, '.');
    if (firstDot <= 0
        || secondDot <= firstDot + 1
        || secondDot >= version.length() - 1
        || version.indexOfChar(secondDot + 1, '.') >= 0)
        return std::nullopt;

    const auto major = parseVersionPart(
        version.substring(0, firstDot));
    const auto minor = parseVersionPart(
        version.substring(firstDot + 1, secondDot));
    const auto patch = parseVersionPart(
        version.substring(secondDot + 1));
    if (!major.has_value()
        || !minor.has_value()
        || !patch.has_value())
        return std::nullopt;

    return std::array<int, 3> {
        *major,
        *minor,
        *patch
    };
}

bool isNewerSemanticVersion(
    const juce::String& candidate,
    const juce::String& current)
{
    const auto candidateParts = parseSemanticVersion(candidate);
    const auto currentParts = parseSemanticVersion(current);
    return candidateParts.has_value()
        && currentParts.has_value()
        && *candidateParts > *currentParts;
}

bool isTrustedStudioDuoReleaseUrl(const juce::String& urlText)
{
    const juce::URL url(urlText);
    return url.isWellFormed()
        && url.getScheme().equalsIgnoreCase("https")
        && url.getDomain().equalsIgnoreCase("github.com")
        && isTrustedReleasePath(
            url.getSubPath(false), "download/v", false);
}

std::optional<UpdateRelease> parseUpdateManifest(
    const juce::String& json,
    UpdatePlatform platform,
    juce::String& error)
{
    error.clear();
    if (platform == UpdatePlatform::unsupported
        || platform == UpdatePlatform::windowsPortable)
    {
        error = "Automatic updates are not available on this platform.";
        return std::nullopt;
    }

    const auto rootValue = juce::JSON::parse(json);
    const auto* root = rootValue.getDynamicObject();
    if (root == nullptr
        || !numericValue(root->getProperty("schemaVersion"))
        || static_cast<int>(root->getProperty("schemaVersion")) != 1)
    {
        error = "The update manifest schema is missing or unsupported.";
        return std::nullopt;
    }

    UpdateRelease release;
    release.version = root->getProperty("version").toString().trim();
    release.publishedAt =
        root->getProperty("publishedAt").toString().trim();
    release.releaseNotesUrl =
        root->getProperty("releaseNotesUrl").toString().trim();
    if (!parseSemanticVersion(release.version).has_value())
    {
        error = "The update manifest contains an invalid version.";
        return std::nullopt;
    }
    if (!validReleaseNotesUrl(
            release.releaseNotesUrl,
            release.version))
    {
        error = "The update manifest contains an untrusted release-notes URL.";
        return std::nullopt;
    }

    const auto* platforms =
        root->getProperty("platforms").getDynamicObject();
    const auto platformKey =
        platform == UpdatePlatform::macOS ? "macos" : "windows";
    const auto* assetObject = platforms != nullptr
        ? platforms->getProperty(platformKey).getDynamicObject()
        : nullptr;
    if (assetObject == nullptr)
    {
        error = "The update manifest does not contain a "
            + updatePlatformName(platform)
            + " package.";
        return std::nullopt;
    }

    release.asset.url =
        assetObject->getProperty("url").toString().trim();
    release.asset.fileName =
        assetObject->getProperty("fileName").toString().trim();
    release.asset.sha256 =
        assetObject->getProperty("sha256").toString().trim().toLowerCase();
    const auto sizeValue = assetObject->getProperty("sizeBytes");
    if (!numericValue(sizeValue))
    {
        error = "The update package size is missing.";
        return std::nullopt;
    }
    release.asset.sizeBytes = static_cast<juce::int64>(sizeValue);

    const auto expectedFileName =
        expectedUpdateAssetFileName(platform, release.version);
    const juce::URL assetUrl(release.asset.url);
    if (!isTrustedStudioDuoReleaseUrl(release.asset.url)
        || !isTrustedReleasePath(
            assetUrl.getSubPath(false),
            "download/v" + release.version + "/",
            false))
    {
        error = "The update manifest contains an untrusted package URL.";
        return std::nullopt;
    }
    if (release.asset.fileName != expectedFileName
        || assetUrl.getFileName() != expectedFileName)
    {
        error = "The update manifest contains an unexpected package name.";
        return std::nullopt;
    }
    if (!validSha256(release.asset.sha256))
    {
        error = "The update manifest contains an invalid SHA-256 checksum.";
        return std::nullopt;
    }
    if (release.asset.sizeBytes <= 0
        || release.asset.sizeBytes > maximumUpdatePackageBytes)
    {
        error = "The update manifest contains an invalid package size.";
        return std::nullopt;
    }

    return release;
}
}

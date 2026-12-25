# Upstreaming dependency patches

Studio Duo carries local patches for three pinned dependencies. The versioned
`third_party/<dependency>/*.patch` files are applied to the pinned sources at
configure time. The `third_party/<dependency>/upstream/*.diff` files are the
same fixes regenerated against each upstream head, ready to submit. They are
not applied by the build and are not part of the CI dependency-cache key.

Tracking issue: [synctune-music/studio-duo#72](https://github.com/synctune-music/studio-duo/issues/72).

## Status

Checked on 2026-12-12.

| Local patch | Upstream head checked | Fix upstream? | Submission file |
|---|---|---|---|
| `juce/9.0.3-catalog-restore.patch` | JUCE `develop` `be837c69` | No | `juce/upstream/develop-catalog-restore.diff` |
| `juce/9.0.3-framed-ipc.patch` | JUCE `develop` `be837c69` | No | `juce/upstream/develop-framed-ipc.diff` |
| `juce/9.0.3-private-ipc.patch` | JUCE `develop` `be837c69` | No | `juce/upstream/develop-private-ipc.diff` |
| `juce/9.0.3-wav-genre.patch` | JUCE `develop` `be837c69` | No | `juce/upstream/develop-wav-genre.diff` |
| `juce/9.0.3-ogg-copyright.patch` | JUCE `develop` `be837c69` | No | `juce/upstream/develop-ogg-copyright.diff` |
| `lame/4.0-portability.patch` (`VbrTag.c`, `VbrTag.h`) | LAME SVN trunk r7175 | Obsolete: the macro and the `toc` null check were removed by a trunk refactor | None needed |
| `lame/4.0-portability.patch` (`machine.h`) and `lame/4.0-preset-portability.patch` | LAME SVN trunk r7175 | No | `lame/upstream/trunk-r7175-fabs-portability.diff` |
| `libsamplerate/0.2.2-cmake.patch` (version range) | libsamplerate `master` `0844c208` | No, `3.16..3.20` still has two dots | `libsamplerate/upstream/master-cmake-version-range.diff` |
| `libsamplerate/0.2.2-cmake.patch` (MSVC runtime policy) | libsamplerate `master` `0844c208` | Yes, upstream removed the `CMP0091` block | None needed |

Every submission file passes `git apply --check` on a clean checkout of the
listed upstream revision. None has been compiled against the upstream head:
the JUCE changes are identical to the ones built and tested here against 9.0.3
and the surrounding upstream code is unchanged.

## Submitting

Submissions are made by a maintainer, not by automation.

### JUCE

1. Sign the [JUCE Contribution Licence Agreement](https://cla.juce.com/). The
   pull-request build fails for unsigned authors or committers.
2. Base the work on `develop`. JUCE does not merge pull requests directly. It
   reproduces accepted changes in its private repository and may rewrite them.
3. Open one pull request per fix so each can be accepted on its own:
   - **Catalog restore.** `KnownPluginList::recreateFromXml` calls `addType`
     per descriptor, which scans the list each time and is quadratic for large
     catalogs. The patch builds the list once using an index keyed on
     file, legacy ID and current ID, then swaps it in under `typesArrayLock`
     and sends one change message. Duplicate identity, last-duplicate metadata,
     resulting order and blacklist entries are unchanged.
   - **Framed IPC.** `InterprocessConnection::sendMessage` can be called from
     several threads, so a payload larger than the pipe's atomic-write limit can
     interleave with another message. The patch serializes whole-message writes
     with a `CriticalSection`. `readNextMessage` also delivered a zero-padded
     block when the payload read stopped early. The patch treats a short payload
     as a lost connection.
   - **WAV genre.** Accept and write the standard RIFF `IGNR` chunk next to the
     existing `GENR` one.
   - **Ogg copyright.** Read and write the Vorbis `COPYRIGHT` comment.
4. Propose the `TMPDIR` change on the
   [JUCE forum](https://forum.juce.com/c/feature-requests/) first. It changes
   where relative POSIX named pipes are created, so both ends of a connection
   must agree on `TMPDIR`. That is a behavior change, not a bug fix.

JUCE files use CRLF line endings. The `juce/upstream/*.diff` files keep them
and are stored byte-for-byte (see `.gitattributes`). Apply them with
`git apply` in a JUCE checkout that has `core.autocrlf` unset.

### LAME

LAME is developed in SVN on SourceForge. Attach
`trunk-r7175-fabs-portability.diff` to a ticket in the
[patch tracker](https://sourceforge.net/p/lame/patches/). It makes the `fabs`
argument promotions explicit in `EQ` and `SET_OPTION`, which removes
integer-to-`fabs` diagnostics without changing results. Apply it from the
`lame` directory of a trunk checkout with `patch -p1`.

### libsamplerate

Open a pull request against
[`libsndfile/libsamplerate`](https://github.com/libsndfile/libsamplerate)
`master` with `master-cmake-version-range.diff`. CMake policy ranges need three
dots (`3.16...3.20`). With two dots the string is parsed as a plain version
and no policy maximum is set.

## Retiring a local patch

Remove a `third_party/<dependency>/*.patch` file only after both are true:

1. The fix is in an upstream release or commit that Studio Duo can pin.
2. The pin in `CMakeLists.txt` has been updated and CI is green without the
   patch.

Then delete the patch, its `studio_duo_apply_dependency_patch` call, the
matching `upstream/*.diff` file and its row above, and update
[development.md](development.md) and the bundled LAME modification notice where
they mention it. JUCE is pinned at 9.0.3 while upstream has tagged 9.0.7, and
libsamplerate has no release after 0.2.2, so retiring those patches needs a pin
bump or a commit pin.

## Refreshing the submission files

When an upstream head moves and a file no longer applies, apply the versioned
local patch to a clean upstream checkout with `git apply --ignore-whitespace`,
resolve any drift, keep upstream line endings, write the result of `git diff`
to the `upstream/` directory, and update the revision in the table.

# Making a release

For the maintainer. The description of an update is signed on a PC, because that key must not be online. Setup itself can come from the same PC or, for a Windows signature, from GitHub: see [Windows signature](#windows-signature).

## Once: the update key

```powershell
powershell -ExecutionPolicy Bypass -File tools\new-update-key.ps1 -Key "D:\Safe place\pluto.plutokey"
```

It asks for a passphrase, writes the encrypted private key to the place you choose and the public key to `src\core\update_key.h`. Commit that header. Keep a backup of the key file and the passphrase away from this folder. If they are lost, no installed Pluto can update itself any more and everyone has to download the next version once by hand.

## Each version

1. Change the version in `src\core\version.h` and add an entry to `src\core\changelog.h`.
2. Build, test and package:

   ```powershell
   powershell -ExecutionPolicy Bypass -File installer\package.ps1
   powershell -ExecutionPolicy Bypass -File tools\test-all.ps1
   ```

3. Sign the description of the update:

   ```powershell
   powershell -ExecutionPolicy Bypass -File tools\sign-update.ps1 -Setup dist\PlutoSetup-1.2.0.exe -Key "D:\Safe place\pluto.plutokey"
   ```

4. Install the setup over the previous version in Windows Sandbox.
5. Merge `dev` into `main` and tag it `v1.2.0`.
6. Make the GitHub release for that tag as a **draft**. Upload exactly three files.
   - `PlutoSetup-1.2.0.exe`
   - `pluto-update.txt`
   - `Pluto-Dependency-Sources.zip` containing the original dependency source archives and build scripts described below

   Put the installer SHA-256 and a direct link to the dependency ZIP in the release notes. Tell users that Setup is the only download they need to install Pluto. GitHub adds two repository source links automatically, bringing the visible total to five.
7. Publish the draft when every file is there. Installed copies look at the *latest* release, so a release without `pluto-update.txt` makes their check fail. Never mark such a release as latest.
8. Add the new row to `tools\test-changelog.py`; the test prints it.

Never change the files of a published release. Make a new version instead.

## Windows signature

The [code signing policy](code-signing.md) says what is signed and by whom. This works once SignPath Foundation has accepted Pluto. Until then the workflow makes an unsigned Setup, which is useful for checking that GitHub builds the same thing as the PC.

Once, at SignPath: create the project `pluto` for this repository, link the GitHub.com trusted build system, and add the artifact configurations `program-files` and `setup` from the files in [.signpath](../.signpath). Add the policies `test-signing` and `release-signing`, both limited to the `main` branch. In this repository add the variable `SIGNPATH_ORGANIZATION_ID` and the secret `SIGNPATH_API_TOKEN`.

For each version, after steps 1 and 2 above:

1. Merge the tested commit into `main`. Run **Release build** from `main` with `test-signing` and try the result in Windows Sandbox.
2. Run it again with `release-signing`. Approve the program files at SignPath, then Setup. Each request waits for two hours.
3. Download **Setup, signed**. Run `installer\check-signed.ps1` on it, then test installing, updating, repairing and removing this exact file.
4. Continue with step 3 above. The update description contains the size and SHA-256 of Setup, so make it after the Windows signature. Tag the commit that was built.

## Dependency sources

For each release, match the actual shipped binaries against `installer/THIRD-PARTY.txt` and the build inputs. Check the source versions and build scripts again when upgrading dependencies.

## Media builds from 1.1.0

1. Build the Windows x64 media fork with the reviewed lock file on a clean runner. Check every changed revision, upstream notice and workflow change. Use the binary and source ZIPs from a single passing run. Check the hashes from GitHub before inspecting the archives. Inspect each executable and library with dumpbin /dependents. Reject unexpected imports, including vendor GPU runtimes like vulkan-1.dll, even if they happen to be installed on the test PC.
2. Run `python tools/media-notices.py Pluto-Dependency-Sources.zip build/media-notices.txt` with Python 3.11 or newer. Check all packages, headers, copyright statements and attribution requirements manually. Compare the result with `third_party/media/NOTICES.txt`. Keep the full Draco and GPL texts in Setup. Verify that BUILD.txt names the correct public commit, that its recipe and patches download, and that the source lock, binary inventory and runner outputs agree.
3. Verify the media archive, update the product pins and headers, test a clean fetch and run the complete Windows release checks. Keep matching sources available with any distributed binaries in the media repository. Keep the three uploads in the Pluto repository. Rename the verified source artifact to `Pluto-Dependency-Sources.zip` without changing its bytes. Recheck the draft and public source ZIPs against the original digest and every entry. Keep links to the build scripts and the source archive together in the notes.
   Run `python tools/test-media-tools.py build/Release` on Windows. This includes portrait Gaussian blur on unaligned rows and codec round trips. Also run the full video editor suite against the same tools. Confirm that seeking while a timeline reloads keeps the selected frame and that exported portrait frames match the preview.
4. Run `python tools/check-media.py pluto-x64.zip Pluto-Dependency-Sources.zip` against the two downloads. This checks the archive digests, revision, package inventory, headers, binaries, license pins and generated notices together. Repeat against the release downloads before announcing the build.

## Historical inventory

The 1.0.0 through 1.0.2 ZIPs have four files at their root. This inventory does not include the transitive media libraries. Never reuse it as the source set for a new build.

| File | Covers |
| --- | --- |
| `ffmpeg-9.1.tar.xz` | FFmpeg and FFprobe command-line tools |
| `ffmpeg-cd4e96eb3.tar.gz` | FFmpeg inside libmpv |
| `mpv-bcde6b93cc.tar.gz` | mpv source |
| `mpv-winbuild-cmake-20261111.tar.gz` | Windows build scripts |

Keep the input archives intact. Use an explicit file list and store the already compressed archives without recompressing them. Keep inputs outside the upload directory. Never upload them separately. Do not include logs, keys, symbols or unrelated files.

1. Record each approved input's filename, byte count and SHA-256. Confirm that each archive opens and contains the expected sources.
2. Open the ZIP and compare the exact entry list, sizes and SHA-256 of the unzipped files against that record. Reject duplicates, missing files, extra entries and mismatches.
3. Download the draft ZIP using GitHub CLI, compare its digest and repeat the entry checks before publishing. Recheck the public URL after publication. Keep the archive available alongside the corresponding release.
4. Link to `https://github.com/Suraj-az/Pluto/releases/download/vX.Y.Z/Pluto-Dependency-Sources.zip` with the actual tag substituted. The installer and signed update manifest retain their existing names and locations.

## Security checks

Use the same output directory for all checks. For example, after packaging with `-VersionedSetup`, adjust the version in these commands to match Setup.

```powershell
python tools\check-vendors.py
.\tools\test-model-readers.ps1 -Build build\Release
.\tools\test-hardening.ps1 -Build build\Release -Setup dist\PlutoSetup-1.0.2.exe
python installer\verify-payload.py dist\PlutoSetup-1.0.2.exe build\setup-1.0.2\payload-inventory.json
```

For local preview regression checks on Windows, run the following against a development build. The routing test creates its own coordinator window and runs a separate worker on disposable copies. It never starts a resident. Add `-Measure` for five timings per marked file from request to window visibility. Decoder readiness is a separate measure.

```powershell
.\tools\test-preview-routing.ps1 -Build build\Release -Fixtures build\cases
python tools\test-preview-interaction.py build\Release\Pluto.exe testdata build\preview-check
```

Supply `alpha.png`, `sample.pdf` and `cube_ascii.fbx` in the fixtures directory. Timing also requires `h264.mp4`. The second check uses the usual generated testdata directory and Pillow. The Setup move and window harnesses simulate antivirus refusal and check rollback, error reporting and retry behavior without changing antivirus settings.

In a fresh Windows Sandbox with networking disabled, map a read-only `C:\PlutoInputs` with `tools\test-protected-preview.ps1`, the built `Pluto.exe`, `pdfium.dll`, `libmpv-2.dll` and test fixtures `alpha.png`, `sample.pdf`, `small.txt`, `cube_ascii.fbx` and `h264.mp4`. Map an empty writable `C:\PlutoResults` for reports. Run the script inside the guest and check `protected.txt` for both routing modes, access checks and cleanup. Separately check upgrade, repair, uninstall and a clean install. Verify the manifest signature, the published installer digest and all required source archives before publishing.

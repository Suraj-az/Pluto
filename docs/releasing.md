# Making a release

For the maintainer. Releases are made on a PC, not by GitHub, because the key that signs updates must not be online.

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
6. Make the GitHub release for that tag as a **draft** and upload:
   - `PlutoSetup-1.2.0.exe`
   - `pluto-update.txt`
   - the source archives of FFmpeg and mpv in the versions named in `installer\THIRD-PARTY.txt`, as their licenses ask

   Put the setup's SHA-256 in the text.
7. Publish the draft when every file is there. Installed copies look at the *latest* release, so a release without `pluto-update.txt` makes their check fail. Never mark such a release as latest.
8. Add the new row to `tools\test-changelog.py`; the test prints it.

Never change the files of a published release. Make a new version instead.

## Security checks

Use the same output directory for all checks. For example, after packaging with `-VersionedSetup`, adjust the version in these commands to match Setup.

```powershell
python tools\check-vendors.py
.\tools\test-model-readers.ps1 -Build build\Release
.\tools\test-hardening.ps1 -Build build\Release -Setup dist\PlutoSetup-1.0.1.exe
python installer\verify-payload.py dist\PlutoSetup-1.0.1.exe build\setup-1.0.1\payload-inventory.json
```

In a fresh Windows Sandbox with networking disabled, map a read-only `C:\PlutoInputs` with `tools\test-protected-preview.ps1`, the built `Pluto.exe`, `pdfium.dll`, `libmpv-2.dll` and test fixtures `alpha.png`, `sample.pdf`, `small.txt`, `cube_ascii.fbx` and `h264.mp4`. Map an empty writable `C:\PlutoResults` for reports. Run the script inside the guest and check `protected.txt` for both routing modes, access checks and cleanup. Separately check upgrade, repair, uninstall and a clean install. Verify the manifest signature, the published installer digest and all required source archives before publishing.

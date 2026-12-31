# Contributing to Pluto

Thanks for helping. Bug reports, ideas, file types that don't work and pull requests are all welcome.

## Report a problem or suggest something

[Open an issue](https://github.com/Suraj-az/Pluto/issues/new/choose) and pick the form that fits. For a file that doesn't open, the program that made it and a small sample help most. Security problems go [here](SECURITY.md) instead.

## Build Pluto

You need 64-bit Windows 10 or 11 and the [Visual Studio 2022 Build Tools](https://visualstudio.microsoft.com/downloads/) with **Desktop development with C++**. No CMake, no package manager. [Rust](https://rustup.rs) draws complex SVG files: with rustup installed the build fetches the right version by itself. Without Rust, build with `-NoRust`, and those drawings miss their text and effects. The dependency script uses Windows tar.exe to extract the verified ZIP and tar.gz files.

```powershell
powershell -ExecutionPolicy Bypass -File tools\fetch-deps.ps1     # libmpv, PDFium and FFmpeg, checked by SHA-256
powershell -ExecutionPolicy Bypass -File build.ps1                # build\Release\Pluto.exe
```

A build in a folder named `build` counts as a development copy: it doesn't start with Windows, doesn't touch Explorer's thumbnails and doesn't update itself. Quit an installed Pluto first, or the new one hands over to it.

To build one module while working on it: `build.ps1 -Modules image -Out build\image`.

The [code signing policy](docs/code-signing.md) covers who approves a signed release.

The installer: `installer\package.ps1 -NoUpdates` makes `dist\PlutoSetup-<version>.exe`.

## Test

```powershell
python -m venv build\pyenv
build\pyenv\Scripts\pip install -r tools\requirements-test.txt
powershell -ExecutionPolicy Bypass -File tools\make-testdata.ps1
powershell -ExecutionPolicy Bypass -File tools\test-all.ps1 -Build build\Release -Only image,save
```

Without `-Only` every suite runs, which takes about an hour. The tests open windows and use the clipboard, so a virtual machine or Windows Sandbox is a good place for them.

### Preview coverage and timings

Use a full build with the test dependencies above. Each run needs a fresh output directory.

~~~powershell
powershell -ExecutionPolicy Bypass -File tools\test-all.ps1 -Build build\Release -Python build\pyenv\Scripts\python.exe -Only format-inventory,format-samples,preview-contracts,preview-outcomes
build\pyenv\Scripts\python.exe tools\measure-preview.py build\Release\Pluto.exe build\timings testdata\image\alpha.png testdata\docs\sample.pdf testdata\video\h264.mp4 --repeat 31
~~~

The inventory reads the actual preview, editor and thumbnail registrations. It checks the README and Guide, lists conditional formats and keeps installed Office handlers separate. A declared route cannot guarantee a decoder on every PC. Sample checks record the selected provider, input hash and image checks. Put an optional local camera sample at testdata\image\camera.dng. Keep customer files and raw reports private.

The first cycle and warm cycles are separate. Provider ready, window visible and first canvas draw describe different events. A negative timestamp means no observation. The local CPU and transfer byte deltas cover selection through hide in the test process. Use -Extended with a marked routing test for PNG, code and FBX alongside PDF and video. Supply alpha.png, code_sample.cpp and cube_ascii.fbx in the fixtures directory. Video and 3D may draw into a separate window. To time marked copies of sample.pdf and h264.mp4, use tools\test-preview-routing.ps1 with -Measure as described in [the release guide](docs/releasing.md).

## Send a change

1. Branch from `dev` and open the pull request against `dev`. `main` is what was released last.
2. Keep a pull request to one subject. For anything large, open an issue first so nobody works in vain.
3. Run the suites that cover what you changed, and say which ones in the pull request.
4. For a change to the interface, add a picture and follow [DESIGN.md](DESIGN.md).

The rules that matter most:

- **Native C++20 and Win32.** No .NET, no browser engine, no new heavy libraries. The one exception is `rust/pluto_formats`, a small Rust library that draws complex SVG files. It gets bytes and returns pixels, and never opens files or the network.
- **Never block the UI thread.** Reading, decoding and calls into other processes run on a worker.
- **Never lose a file.** Editors save a copy or go through the staged save in `src/edit/edit_save.h`.
- **Nothing leaves the PC.** The only request Pluto makes is the check for a new version.

[docs/architecture.md](docs/architecture.md) explains how the parts fit together.

### Why is everything called `glimpse`?

That was the app's first name. The C++ namespace and the `GLIMPSE_` macros kept it.

## License

Pluto is released under the [GNU General Public License v3.0](LICENSE) or later. By sending a change you agree that it is published under the same license.

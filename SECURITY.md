# Security

Pluto opens files from anywhere, so a file that can crash it, read other files or run code is a security problem.

**Please report it privately:** open the repository's [Security tab](https://github.com/Suraj-az/Pluto/security/advisories/new) and choose **Report a vulnerability**. Don't open a public issue for it.

Helpful to include:

- the Pluto version (Settings > About > Copy version) and your Windows version
- what happens, and the steps to get there
- a small sample file, if you can share one

You get an answer as soon as possible, usually within a week. When a fix is out, you are credited if you like.

Only the latest release gets fixes.

## Protected preview

Pluto automatically checks for the Windows `Zone.Identifier` stream before a single-file preview. Some download tools and file systems omit this marker. An existing 1.0.1 preference to isolate every file is still honored locally, including its restriction on grids. The setting is no longer shown or exported.

Windows starts a fresh low-integrity AppContainer without network capabilities for marked files. It receives a read-only snapshot of the local file and any required bundled preview library. Since 1.7.0 the same container shows the next marked files you move to until you close the preview; before, every file got its own. The snapshot of the last file is removed when the next one is shown. A file that takes over the container could therefore read the ones you look at after it in the same preview, but it still can't write files, use the network or start a program. Original permissions stay unchanged. A confirmed numbered sequence can include matching local frames, up to 10,000 files. Isolated playback uses Windows image codecs for PNG, JPEG, BMP, TIFF and supported WebP frames. Sequences that need an external converter stay unavailable in isolation. The combined input limit is 1 GiB and process memory is capped at 2 GiB. Child processes and external tools are blocked. If a file can't be shown this way, Pluto shows its name, type, size and dates and doesn't open it.

The preview coordinator keeps the original paths. It verifies a recent Edit click or shortcut in the active preview before opening the original directly. It asks for confirmation if it cannot verify the gesture or if you add numbered frames. **Quick Edit runs under your account**. Only open trusted files in the editor. Unmarked previews under the default policy, multi-file grids, Explorer thumbnails, conversion jobs and developer test commands also operate outside the preview boundary. See [processes and limits](docs/architecture.md).

## How updates are protected

Pluto looks for new versions in this repository's releases. It installs one only when its description carries a valid signature made with a key that is not stored on GitHub, and when the downloaded file matches the size and SHA-256 in that description. The details are in [src/core/app_update.h](src/core/app_update.h).

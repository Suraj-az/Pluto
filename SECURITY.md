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

In Settings > General, **Marked downloads** is the default. Before opening a single file in a normal preview, Pluto checks for the Windows `Zone.Identifier` stream. Some download tools and file systems omit that marker. Choose **All files** to request isolation for every single-file preview, including unmarked local files. This mode declines grid requests.

Protected previews display a **Protected** label. Windows starts a fresh low-integrity AppContainer without network capabilities. Pluto gives it a read-only snapshot of one local file and, if needed, a bundled preview library. The original permissions stay unchanged. Protected previews have a 1 GiB input limit and a 2 GiB process memory limit. They cannot use Quick Edit, launch external tools or rely on neighbouring assets. If isolation fails, Pluto stops that preview.

The normal preview coordinator still runs under your user account. Unmarked files under the default policy, multi-file grids, Explorer thumbnail generation, Quick Edit, conversion jobs and developer test commands are outside this boundary. Keep untrusted files out of those workflows. See [processes and limits](docs/architecture.md).

## How updates are protected

Pluto looks for new versions in this repository's releases. It installs one only when its description carries a valid signature made with a key that is not stored on GitHub, and when the downloaded file matches the size and SHA-256 in that description. The details are in [src/core/app_update.h](src/core/app_update.h).

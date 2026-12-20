# Security

Pluto opens files from anywhere, so a file that can crash it, read other files or run code is a security problem.

**Please report it privately:** open the repository's [Security tab](https://github.com/Suraj-az/Pluto/security/advisories/new) and choose **Report a vulnerability**. Don't open a public issue for it.

Helpful to include:

- the Pluto version (Settings > About > Copy version) and your Windows version
- what happens, and the steps to get there
- a small sample file, if you can share one

You get an answer as soon as possible, usually within a week. When a fix is out, you are credited if you like.

Only the latest release gets fixes.

## How updates are protected

Pluto looks for new versions in this repository's releases. It installs one only when its description carries a valid signature made with a key that is not stored on GitHub, and when the downloaded file matches the size and SHA-256 in that description. The details are in [src/core/app_update.h](src/core/app_update.h).

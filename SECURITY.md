# Security

## Report a problem

Pluto opens files from anywhere, so a file that can crash it, read your other files or run code is a security problem.

**Please report it privately:** choose [Report a vulnerability](https://github.com/Suraj-az/Pluto/security/advisories/new) instead of opening a public issue.

Helpful to include:

- your Pluto version (Settings > About > Copy version) and Windows version
- what happens, and the steps to get there
- a small sample file, if you can share one

You get an answer as soon as possible, usually within a week. When a fix is out, you are credited if you like. Fixes go into the latest release only, so please keep Pluto up to date.

## Protected preview

When you preview a single file that Windows has marked as downloaded, Pluto opens a read-only copy of it in a locked-down Windows container. The preview can't go online, change your files or start other programs. If a file can't be shown this way, you see its name, type, size and dates instead.

This protection doesn't cover everything:

- **Files without the mark.** Some download tools and drives don't add it.
- **Quick Edit.** It opens the original file under your own account, so only edit files you trust.
- **Grids of several files, Explorer thumbnails and conversions.**

[How it works in detail](docs/architecture.md#protected-previews)

## How updates are protected

Pluto gets new versions from this project's GitHub releases. Before it installs one, it checks a digital signature and makes sure the download is complete and unchanged.

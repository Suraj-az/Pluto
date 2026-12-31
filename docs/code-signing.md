# Code signing policy

**Status:** Pluto's Windows files are not signed yet. We are applying to SignPath Foundation, and this policy describes how signing works once Pluto is accepted. Until then Windows shows an unknown publisher, and every release lists the SHA-256 of its Setup.

Free code signing provided by [SignPath.io](https://about.signpath.io), certificate by [SignPath Foundation](https://signpath.org).

## What is signed

- `PlutoSetup-<version>.exe`
- The files inside it that are built from this repository: `Pluto.exe`, `PlutoHook32.dll`, `PlutoHook32.exe`, `PlutoHook64.dll` and `PlutoThumbs64.dll`

FFmpeg, FFprobe, libmpv and PDFium are other projects' work. Pluto ships them with their licences and doesn't sign them. Their exact versions and checksums are in [third_party/VERSIONS.md](../third_party/VERSIONS.md).

## How a file gets its signature

1. GitHub builds Pluto from the `main` branch with the public [release workflow](../.github/workflows/release.yml), on GitHub's own machines.
2. SignPath checks that the files come from that build.
3. An approver looks at each request and approves it by hand.

Signed files name **SignPath Foundation** as their publisher, with Pluto as the product.

Updates carry a second signature that Pluto checks before it installs one. See [How updates are protected](../SECURITY.md#how-updates-are-protected).

## Who does what

| Role | Who |
| --- | --- |
| Committers and reviewers | [Suraj-az](https://github.com/Suraj-az) |
| Approvers | [Suraj-az](https://github.com/Suraj-az) |

Changes from anyone else come as a pull request and are reviewed before they are merged. Everyone with a role uses multi-factor authentication for GitHub and SignPath.

## Privacy

Pluto doesn't collect anything about you or your files, and has no accounts, ads or usage statistics.

It connects to the internet for one purpose, its own updates:

- Once a day it asks GitHub for the latest version. The request contains nothing about your PC or your files. As with any web request, GitHub sees your IP address. See [GitHub's privacy statement](https://docs.github.com/en/site-policy/privacy-policies/github-general-privacy-statement).
- It downloads an update only when you choose to install it.

To turn the check off, open **Settings > About** and switch off **Check for updates automatically**.

Links you click, such as this project's page or a photo's place on a map, open in your browser.

## Removing Pluto

Open **Settings > Apps > Installed apps** in Windows, find Pluto and choose **Uninstall**.

## Report a problem

If a signed file looks wrong or does something it shouldn't, [report it privately](https://github.com/Suraj-az/Pluto/security/advisories/new).

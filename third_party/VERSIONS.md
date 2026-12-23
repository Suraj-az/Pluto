# Pluto dependencies

## Vendored model readers

| Source | Version and immutable revision | Files carried in Pluto |
| --- | --- | --- |
| ufbx | [v0.23.1](https://github.com/ufbx/ufbx/tree/26a482ae66871d7de36eb722aa060bce95bce274) | model/ufbx, source, header and license |
| Google Draco | [1.5.7](https://github.com/google/draco/tree/8786740086a9f4d83f44aa83badfbea4dce7a1b5) | draco, decoder subset and license. Pluto supplies src/draco/draco_features.h |
| cgltf | [v1.15](https://github.com/jkuhlmann/cgltf/tree/360db1a95480fe102ae9c69b27c5d101167ff5ba) | model/cgltf with a local parser adjustment. Preserve the local diff when updating |
| tinyobjloader | [v2.0.0rc13](https://github.com/tinyobjloader/tinyobjloader/tree/2945a967c5303b2c8c14174117c45f3302591150) | model/tinyobj |

## Rust packages

[resvg](https://github.com/linebender/resvg) 0.51.0 and what it uses, in `rust/pluto_formats`. Cargo.lock pins every version and its checksum, rust-toolchain.toml the compiler. They come from crates.io, nothing is carried here. After a change run **python tools/rust-notices.py** and review the new licences.

## Packaged dependencies

The download script [pins upstream archives](../tools/fetch-deps.ps1) and [the release inventory](../installer/release-inputs.json) pins the shipped bytes. Review both together.

* libmpv, FFmpeg and ffprobe are built together in [Pluto-media](https://github.com/Suraj-az/Pluto-media). Check the build revision, artifact hashes and complete source lock in the [media inventory](media/build.json) before changing a binary. The release source ZIP includes the exact mpv and FFmpeg inputs.
* PDFium comes from pdfium-binaries chromium/8165.

## Maintenance

Run **python tools/check-vendors.py** before building. The offline check includes file names and contents, with CRLF normalized. It catches drift in the reviewed snapshot, including the local decoder configuration. It cannot authenticate a new snapshot by itself.

Before each release check upstream advisories and releases for these revisions. On an update compare every vendored path with the new upstream tree, review local differences, update the commit link and fingerprints together, and rerun the model tests. Review the binary inputs, corresponding sources and redistributable license files when changing an external package.

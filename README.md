<p align="center"><img src="docs/images/header.webp" width="100%" alt="Pluto. See what’s in any file. Just press Space."></p>

<p align="center">
<a href="LICENSE"><img src="https://img.shields.io/badge/license-GPL--3.0-blue" alt="License: GPL-3.0"></a>
<a href="#install"><img src="https://img.shields.io/badge/platform-Windows-blue" alt="Platform: Windows"></a>
<a href="#how-its-built"><img src="https://img.shields.io/badge/C%2B%2B-20-blue" alt="C++20"></a>
<a href="https://github.com/Suraj-az/Pluto/releases/latest"><img src="https://img.shields.io/github/v/release/Suraj-az/Pluto?label=release&color=blue" alt="Latest release"></a>
<a href="https://buymeacoffee.com/suraj.az"><img src="https://img.shields.io/badge/donate-Buy%20Me%20a%20Coffee-ffdd00" alt="Donate: Buy Me a Coffee"></a>
</p>

<p align="center"><a href="#install">Install</a> · <a href="#what-it-can-preview">What it can preview</a> · <a href="#what-you-can-do">What you can do</a> · <a href="#how-its-built">How it’s built</a> · <a href="#support-pluto">Support</a></p>

<table align="center">
<tr>
<td width="240" align="center"><b>470+ file types</b><br><sub>from ProRes to Photoshop to Blender</sub></td>
<td width="240" align="center"><b>No browser inside</b><br><sub>native C++, drawn with Direct2D</sub></td>
<td width="240" align="center"><b>Private</b><br><sub>your files never leave your PC</sub></td>
</tr>
</table>

## Install

Download **PlutoSetup** from the [latest release](https://github.com/Suraj-az/Pluto/releases/latest) and run it.

<sub>64-bit Windows 10 or 11 · about 77 MB · no administrator rights needed · Pluto tells you when there’s an update</sub>

<details>
<summary><b>Windows says “Windows protected your PC”?</b></summary>
<br>

Pluto does not yet have an Authenticode publisher signature. Download Setup from this project's GitHub releases and check the published hash. If antivirus reports a threat, leave the file blocked and report the detection privately through [Security](SECURITY.md).

Every release lists the SHA-256 checksum of its setup. To compare it with your download, run this in PowerShell:

```powershell
Get-FileHash .\PlutoSetup-1.0.2.exe
```
</details>

<details>
<summary><b>Build from source</b></summary>
<br>

You need Windows 10 or 11 and the [Visual Studio 2022 Build Tools](https://visualstudio.microsoft.com/downloads/) with the C++ workload.

```powershell
git clone https://github.com/Suraj-az/Pluto.git
cd Pluto
powershell -ExecutionPolicy Bypass -File tools\fetch-deps.ps1
powershell -ExecutionPolicy Bypass -File build.ps1
.\build\Release\Pluto.exe
```

More in [CONTRIBUTING.md](CONTRIBUTING.md).
</details>

## What it can preview

<table>
<tr>
<td width="33%" valign="top"><img src="docs/images/icons/video.svg" width="22" height="22" alt=""><br><b>Video</b><br><sub>MP4, MOV, MKV, WebM, AVI, MXF, MTS, FLV, MPEG, VOB. ProRes, DNxHR, CineForm, HEVC, AV1 and VP9 play right away.</sub></td>
<td width="33%" valign="top"><img src="docs/images/icons/model.svg" width="22" height="22" alt=""><br><b>3D models</b><br><sub>Blender, FBX, glTF, GLB, OBJ, STL, PLY, 3MF. With textures, skeletons and animation.</sub></td>
<td width="33%" valign="top"><img src="docs/images/icons/project.svg" width="22" height="22" alt=""><br><b>Project files</b><br><sub>Premiere Pro, After Effects, motion graphics templates, Unreal Engine, Houdini, PureRef.</sub></td>
</tr>
<tr>
<td width="33%" valign="top"><img src="docs/images/icons/picture.svg" width="22" height="22" alt=""><br><b>Pictures</b><br><sub>JPEG, PNG, WebP, HEIC, AVIF, JPEG XL, GIF, SVG, TIFF, and Photoshop files with their layers.</sub></td>
<td width="33%" valign="top"><img src="docs/images/icons/camera.svg" width="22" height="22" alt=""><br><b>Camera RAW</b><br><sub>Canon, Nikon, Sony, Fujifilm, Panasonic, Olympus, Pentax, Hasselblad, Phase One, DNG.</sub></td>
<td width="33%" valign="top"><img src="docs/images/icons/film.svg" width="22" height="22" alt=""><br><b>VFX images</b><br><sub>OpenEXR with passes and Cryptomatte, DPX, Cineon, HDR, TGA. Numbered frames play as video.</sub></td>
</tr>
<tr>
<td width="33%" valign="top"><img src="docs/images/icons/audio.svg" width="22" height="22" alt=""><br><b>Audio</b><br><sub>MP3, WAV, FLAC, AAC, ALAC, Opus, OGG, AIFF, WMA, DSD, DTS, AC-3, TrueHD.</sub></td>
<td width="33%" valign="top"><img src="docs/images/icons/pdf.svg" width="22" height="22" alt=""><br><b>PDF and Office</b><br><sub>PDF pages and a built-in reading view for modern Word, Excel, PowerPoint and OpenDocument text files.</sub></td>
<td width="33%" valign="top"><img src="docs/images/icons/code.svg" width="22" height="22" alt=""><br><b>Text and code</b><br><sub>JSON, XML, Python, C++, shaders, logs, subtitles. Also Markdown and CSV tables.</sub></td>
</tr>
<tr>
<td width="33%" valign="top"><img src="docs/images/icons/archive.svg" width="22" height="22" alt=""><br><b>Archives</b><br><sub>ZIP, 7z, RAR, TAR, GZ, XZ, ZST, ISO, CAB, APK, JAR. Look inside without extracting.</sub></td>
<td width="33%" valign="top"><img src="docs/images/icons/font.svg" width="22" height="22" alt=""><br><b>Fonts</b><br><sub>TTF, OTF, TTC, OTC, WOFF, WOFF2. Type your own sample text.</sub></td>
<td width="33%" valign="top"><img src="docs/images/icons/folder.svg" width="22" height="22" alt=""><br><b>Folders</b><br><sub>Look inside a folder, see free space on a drive, or check where a shortcut goes.</sub></td>
</tr>
</table>

<details>
<summary><b>Every file extension</b></summary>
<br>

**Video**<br>
MPEG-4 / QuickTime: `mp4`, `m4v`, `mov`, `qt`, `3gp`, `3g2`, `f4v`<br>
Matroska / WebM: `mkv`, `mk3d`, `webm`<br>
Professional & camera: `mxf`, `dv`, `mts`, `m2ts`, `m2t`, `mod`, `tod`<br>
MPEG & broadcast: `mpg`, `mpeg`, `mpe`, `m1v`, `m2v`, `vob`, `ts`, `tsv`<br>
Windows & legacy: `avi`, `wmv`, `asf`, `divx`, `xvid`, `flv`, `rm`, `rmvb`, `bik`, `ogv`, `ogm`<br>
Raw streams: `h264`, `264`, `hevc`, `265`, `av1`, `obu`, `ivf`, `vc1`, `y4m`, `nut`, `mjpeg`, `mjpg`

**Audio**<br>
Everyday: `mp3`, `m4a`, `aac`, `wav`, `wave`, `flac`, `ogg`, `oga`, `opus`, `wma`, `weba`<br>
Lossless & hi-res: `alac`, `aif`, `aiff`, `aifc`, `caf`, `ape`, `wv`, `tta`, `dsf`, `dff`, `w64`, `rf64`<br>
Surround & film: `ac3`, `eac3`, `dts`, `thd`, `mlp`, `mka`<br>
Audiobooks & ringtones: `m4b`, `m4r`<br>
Other: `mp2`, `mpa`, `amr`, `mpc`, `spx`, `au`, `snd`, `ra`

**Images**<br>
Everyday: `jpg`, `jpeg`, `jpe`, `jfif`, `png`, `apng`, `gif`, `bmp`, `dib`, `webp`, `tif`, `tiff`, `ico`, `cur`<br>
Modern: `heic`, `heif`, `hif`, `avif`, `jxl`, `jxr`, `wdp`, `hdp`, `qoi`<br>
Vector: `svg`<br>
Pro / VFX: `exr`, `dpx`, `cin`, `hdr`, `pic`, `tga`, `icb`, `vda`, `vst`, `psd`, `psb`, `dds`, `sgi`, `rgb`, `rgba`, `bw`, `pfm`, `phm`<br>
Camera RAW: `cr2`, `cr3`, `crw`, `nef`, `nrw`, `arw`, `srf`, `sr2`, `dng`, `orf`, `rw2`, `raf`, `pef`, `srw`, `x3f`, `3fr`, `erf`, `kdc`, `mos`, `mrw`, `raw`, `rwl`, `iiq`<br>
JPEG 2000: `jp2`, `j2k`, `j2c`, `jpc`, `jpx`, `jpf`, `jph`<br>
Classic & scientific: `pcx`, `ras`, `sun`, `im1`, `im8`, `im24`, `im32`, `xwd`, `pbm`, `pgm`, `ppm`, `pnm`, `pam`, `pcd`, `wbmp`, `xbm`, `xpm`, `fits`, `fit`, `fts`

**3D models**<br>
Blender: `blend`, `blend1`, `blend2`<br>
glTF: `gltf`, `glb`<br>
Autodesk FBX: `fbx`<br>
Wavefront OBJ: `obj`<br>
3D printing & scans: `stl`, `3mf`, `ply`

**Projects**<br>
Premiere Pro: `prproj`<br>
After Effects: `aep`, `aepx`<br>
Templates: `mogrt`<br>
Unreal Engine: `uasset`, `umap`<br>
PureRef: `pur`<br>
Houdini: `hip`, `hiplc`, `hipnc`

**PDF**<br>
Documents: `pdf`

**Text & code**<br>
Plain text & logs: `txt`, `text`, `log`, `out`, `err`, `nfo`, `diz`, `readme`, `license`<br>
C, C++ & C#: `c`, `h`, `cpp`, `cc`, `cxx`, `c++`, `hpp`, `hh`, `hxx`, `h++`, `inl`, `ipp`, `cu`, `cuh`, `ino`, `cs`, `csx`<br>
Web: `html`, `htm`, `xhtml`, `css`, `scss`, `sass`, `less`, `js`, `mjs`, `cjs`, `ts`, `mts`, `cts`, `tsx`, `jsx`, `vue`, `svelte`, `astro`, `php`, `jsp`, `aspx`, `cshtml`, `razor`, `hbs`, `twig`, `erb`, `webmanifest`<br>
Scripting & shell: `py`, `pyw`, `pyi`, `pyx`, `rb`, `rake`, `gemspec`, `pl`, `pm`, `lua`, `luau`, `r`, `rmd`, `sh`, `bash`, `zsh`, `fish`, `ksh`, `ps1`, `psm1`, `psd1`, `psm`, `ps1xml`, `bat`, `cmd`, `vbs`, `vb`, `bas`, `vba`, `frm`, `awk`, `sed`, `tcl`<br>
Java, .NET & mobile: `java`, `kt`, `kts`, `scala`, `sc`, `sbt`, `groovy`, `gvy`, `gradle`, `swift`, `dart`, `m`, `mm`, `fs`, `fsx`, `fsi`<br>
Systems & functional: `go`, `rs`, `zig`, `zon`, `nim`, `nims`, `v`, `sv`, `svh`, `vhd`, `vhdl`, `asm`, `s`, `hs`, `lhs`, `elm`, `ml`, `mli`, `clj`, `cljs`, `cljc`, `edn`, `ex`, `exs`, `erl`, `hrl`, `el`, `lisp`, `scm`, `rkt`<br>
Shaders: `hlsl`, `hlsli`, `fx`, `fxh`, `glsl`, `vert`, `frag`, `comp`, `geom`, `wgsl`, `shader`, `cg`<br>
Data & config: `json`, `jsonc`, `json5`, `jsonl`, `ndjson`, `geojson`, `xml`, `xaml`, `xsd`, `xsl`, `xslt`, `yaml`, `yml`, `toml`, `ini`, `cfg`, `conf`, `config`, `cnf`, `env`, `properties`, `plist`, `reg`, `inf`, `manifest`, `lock`, `resx`<br>
Query & schema: `sql`, `psql`, `pgsql`, `graphql`, `gql`, `proto`<br>
Build & project: `cmake`, `mk`, `mak`, `makefile`, `dockerfile`, `csproj`, `vcxproj`, `vbproj`, `fsproj`, `sln`, `props`, `targets`, `filters`, `nuspec`, `natvis`, `user`, `ruleset`, `code-workspace`, `storyboard`, `xib`, `wxs`, `fcpxml`, `service`, `desktop`<br>
Docs & patches: `tex`, `sty`, `cls`, `ltx`, `bib`, `rst`, `adoc`, `asciidoc`, `diff`, `patch`, `rej`<br>
Subtitles: `srt`, `vtt`, `ass`, `ssa`

**Markdown & CSV**<br>
Markdown: `md`, `markdown`, `mdown`, `mkd`, `mdx`<br>
Tables: `csv`, `tsv`, `tab`

**Archives**<br>
ZIP family: `zip`, `jar`, `apk`, `aab`, `xpi`, `nupkg`, `whl`, `vsix`, `appx`, `msix`<br>
Other archives: `7z`, `rar`, `tar`, `gz`, `tgz`, `bz2`, `tbz2`, `tbz`, `xz`, `txz`, `zst`, `tzst`, `lz4`<br>
Disc & installer images: `iso`, `cab`

**Fonts**<br>
Desktop fonts: `ttf`, `otf`, `ttc`, `otc`<br>
Web fonts: `woff`, `woff2`

**Folders & shortcuts**<br>
Shortcuts: `lnk`, `url`

**Office**<br>
Pluto reads text, tables, worksheets and slide text in modern Word, Excel, PowerPoint and ODT files by default. Right-click a workbook and choose **Worksheet** to switch between the first 128 visible worksheets. Pluto shows up to 500 rows and 40 columns per sheet. A saved Office opt-out is preserved. For original layout, older binary documents, RTF, mail, contacts and other Office formats, enable **Use installed Office preview handlers** in Settings → File types. Those previews depend on installed software. Protected previews use the built-in reader only.<br>
Word & documents: `docx`, `docm`, `dotx`, `dotm`, `doc`, `dot`, `rtf`, `odt`<br>
Excel & spreadsheets: `xlsx`, `xlsm`, `xltx`, `xls`, `xlsb`, `ods`<br>
PowerPoint & presentations: `pptx`, `pptm`, `ppsx`, `potx`, `ppt`, `pps`, `odp`<br>
Outlook & more: `msg`, `eml`, `vcf`, `contact`, `pub`, `vsd`, `vsdx`

**Dotfiles**<br>
`.babelrc` `.bash_profile` `.bashrc` `.clang-format` `.clang-tidy` `.dockerignore` `.editorconfig` `.eslintrc` `.gitattributes` `.gitconfig` `.gitignore` `.gitmodules` `.npmignore` `.npmrc` `.prettierrc` `.profile` `.zshrc`

Pluto checks ambiguous TS, MTS and TSV files for video or text before choosing a viewer. Other readable text can open even without a known extension. Some images require Windows codecs, including JPEG XL. Camera RAW can use embedded previews. PSD and PSB show the composite and supported layers. Saved artwork, extracted text and an interactive viewer offer different levels of detail.
</details>

## What you can do

Every preview has an **Edit** button when Pluto can change that kind of file. Here is what you get for each one.

### <img src="docs/images/icons/video.svg" width="20" height="20" alt=""> Video

<table>
<tr><th width="50%">In the preview</th><th width="50%">In the editor</th></tr>
<tr><td><img src="docs/images/previews/video.webp" alt="Video in the preview"></td><td><img src="docs/images/previews/video-edit.webp" alt="Video in the editor"></td></tr>
<tr><td valign="top"><ul><li>Plays at once, with no codec packs to install</li><li>Step through frames, or use J, K and L like in an editing app</li><li>Switch audio tracks and subtitles</li><li>Copy the current frame as a picture</li><li>Info on codec, frame rate, colour and timecode</li></ul></td><td valign="top"><ul><li>Trim, split and join clips on a timeline with several tracks</li><li>Titles, subtitles, layers, transitions, zoom and pan</li><li>Colour, speed, reverse, freeze frame, crop and rotate</li><li>Voice-over, music that dips under speech, volume and fades</li><li>Save a draft, or export MP4, MOV (ProRes), MKV, WebM or GIF</li><li>Simple cuts can keep the original quality</li></ul></td></tr>
</table>

### <img src="docs/images/icons/picture.svg" width="20" height="20" alt=""> Pictures

<table>
<tr><th width="50%">In the preview</th><th width="50%">In the editor</th></tr>
<tr><td><img src="docs/images/previews/picture.webp" alt="Pictures in the preview"></td><td><img src="docs/images/previews/picture-edit.webp" alt="Pictures in the editor"></td></tr>
<tr><td valign="top"><ul><li>Zoom to the pixel and pan</li><li>Select and copy text inside a picture</li><li>Pick a colour and copy its hex value</li><li>Show one Photoshop layer at a time</li><li>Look through EXR passes, channels and Cryptomatte masks</li><li>Compare two pictures side by side</li></ul></td><td valign="top"><ul><li>Crop, straighten, fix perspective, resize</li><li>Light and colour, with a histogram</li><li>Arrows, callouts, numbered steps and text</li><li>Find and cover private details</li><li>Backgrounds, margins and round corners</li><li>Save as JPEG, PNG, WebP, AVIF or TIFF, or fit a file size</li><li>Make smaller copies of many pictures without location data</li></ul></td></tr>
</table>

### <img src="docs/images/icons/pdf.svg" width="20" height="20" alt=""> PDF

<table>
<tr><th width="50%">In the preview</th><th width="50%">In the editor</th></tr>
<tr><td><img src="docs/images/previews/pdf.webp" alt="PDF in the preview"></td><td><img src="docs/images/previews/pdf-edit.webp" alt="PDF in the editor"></td></tr>
<tr><td valign="top"><ul><li>One page or two side by side</li><li>Find, select and copy text</li><li>Read text from a scanned page</li></ul></td><td valign="top"><ul><li>Reorder, rotate, duplicate, insert and extract pages</li><li>Combine or split documents</li><li>Fill forms, add text, highlights, shapes and a handwritten mark</li><li>Search scans and make smaller copies of them</li></ul></td></tr>
</table>

### <img src="docs/images/icons/audio.svg" width="20" height="20" alt=""> Audio

<table>
<tr><th width="50%">In the preview</th><th width="50%">In the editor</th></tr>
<tr><td><img src="docs/images/previews/audio.webp" alt="Audio in the preview"></td><td><img src="docs/images/previews/audio-edit.webp" alt="Audio in the editor"></td></tr>
<tr><td valign="top"><ul><li>Waveform or spectrogram you can click to jump</li><li>Cover art, tags, loudness, musical key and tempo</li></ul></td><td valign="top"><ul><li>Trim, split, fade and change speed without changing pitch</li><li>Set loudness for streaming or broadcast, bleep a word</li><li>Save chapters as separate files</li><li>Export MP3, WAV, AAC, FLAC or OGG</li></ul></td></tr>
</table>

### <img src="docs/images/icons/model.svg" width="20" height="20" alt=""> 3D models

<table>
<tr><th width="50%">In the preview</th><th width="50%">In the editor</th></tr>
<tr><td><img src="docs/images/previews/model.webp" alt="3D models in the preview"></td><td><img src="docs/images/previews/model-edit.webp" alt="3D models in the editor"></td></tr>
<tr><td valign="top"><ul><li>Turn, pan and zoom, with wireframe and grid</li><li>Play animations and show the skeleton</li><li>Find missing textures and connect them</li><li>See Blender scenes without having Blender</li></ul></td><td valign="top"><ul><li>Rotate, mirror, centre and set the real size in units</li><li>Convert to GLB, glTF, OBJ, STL or PLY</li><li>Export an animation as MP4, GIF, PNG frames or GLB</li><li>Save a picture or the current pose</li></ul></td></tr>
</table>

### <img src="docs/images/icons/edit.svg" width="20" height="20" alt=""> Everything else

<table>
<tr>
<td width="50%" align="center"><img src="docs/images/previews/code.webp" alt="Source code in the preview"><br><sub>Code and text</sub></td>
<td width="50%" align="center"><img src="docs/images/previews/archive.webp" alt="An archive in the preview"><br><sub>Inside an archive</sub></td>
</tr>
</table>

| Type | In the preview | In the editor |
| --- | --- | --- |
| **Text and code** | Syntax colours, find, line numbers | Edit, review each replacement, check and format JSON, change encoding and line endings, shift subtitle timing |
| **Markdown** | Formatted page | Write with the preview beside it |
| **CSV tables** | Table with columns and rows | Edit cells, sort, filter, clean rows, remove duplicates. Keeps leading zeros |
| **Word, Excel, PowerPoint** (switch on first) | Text, tables and slides | Fix a passage, cell label or speaker note, find and replace, edit or clear personal info |
| **Archives** | Browse, preview and copy out single files | Add, rename and remove files, extract a selection, save as ZIP, 7z or TAR |
| **Folders** | Contents, with a side preview of each file | Rename many files at once, with a preview and undo |
| **Fonts** | Your own sample text, every style | Check languages and symbols, edit font names, convert TTF, OTF and WOFF |
| **Shortcuts** | Target and start folder | Repair the target, change the icon |
| **Premiere, After Effects, Unreal, Houdini, PureRef** | Sequences, compositions, missing media, saved artwork | Preview only |

### <img src="docs/images/icons/grid.svg" width="20" height="20" alt=""> In every preview

<table>
<tr><td width="50%" valign="top"><b>Everywhere you pick files.</b> File Explorer, the desktop, Open and Save windows, and other file managers such as Total Commander and Directory Opus.</td><td width="50%" valign="top"><b>Convert without an editor.</b> Right-click the preview to convert, compress, resize, merge or rotate one file or many.</td></tr>
<tr><td width="50%" valign="top"><b>Grid view.</b> Select several files and press Space to see them all together.</td><td width="50%" valign="top"><b>Follows your selection.</b> Click another file and the preview changes with it.</td></tr>
<tr><td width="50%" valign="top"><b>Pictures for your files.</b> Explorer thumbnails for 3D models, ProRes, EXR, Photoshop, Unreal and more.</td><td width="50%" valign="top"><b>Info panel.</b> Press I for camera settings, codecs, page counts and everything else about the file.</td></tr>
<tr><td width="50%" valign="top"><b>Your originals are safe.</b> Editing saves a copy unless you choose Replace original.</td><td width="50%" valign="top"><b>Your keys.</b> Change any shortcut in Settings.</td></tr>
</table>

### <img src="docs/images/icons/keys.svg" width="20" height="20" alt=""> Keyboard shortcuts

| | | | |
| --- | --- | --- | --- |
| `Space` | Open or close the preview | `E` | Edit |
| `← →` | Previous or next file | `I` | Show file info |
| `Enter` | Open in the usual app | `Tab` | Grid of the selected files |
| `F` | Full screen | `Ctrl+Shift+P` | Find any action |

## How it’s built

Pluto is written in C++20 on plain Win32, with Direct2D and Direct3D for drawing. [libmpv](https://mpv.io) plays video and sound, [PDFium](https://pdfium.googlesource.com/pdfium/) reads PDFs and [FFmpeg](https://ffmpeg.org) exports. Previews run in their own process, so a broken file can’t take Pluto down with it.

```powershell
.\tools\fetch-deps.ps1     # download libmpv, PDFium and FFmpeg
.\build.ps1                # build\Release\Pluto.exe
```

Pluto goes online for one thing: once a day it asks GitHub for the latest version number. You can switch that off in Settings > About.

More in [CONTRIBUTING.md](CONTRIBUTING.md) and the [architecture notes](docs/architecture.md). Found a bug? [Open an issue](https://github.com/Suraj-az/Pluto/issues/new/choose). Found a security problem? [Report it privately](SECURITY.md).

## License

Pluto is free software under the [GNU General Public License v3.0](LICENSE) or any later version. The parts it’s built on, and their licenses, are listed in [THIRD-PARTY.txt](installer/THIRD-PARTY.txt).

## Support Pluto

Pluto is free and open source, and it always will be. If it saves you a little time every day, you can buy me a coffee. Thank you!

<a href="https://buymeacoffee.com/suraj.az"><img src="docs/images/buy-me-a-coffee.svg" height="48" alt="Buy me a coffee"></a>

<p align="center"><br><img src="docs/images/pluto.svg" width="28" alt=""></p>

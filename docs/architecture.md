# How Pluto is put together

Select a file in File Explorer, press Space, see it. Two things matter more than anything else: the preview is there at once, also while the PC is busy rendering, and nothing is ever lost or changed by looking.

## Processes

| Process | Started by | Does |
| --- | --- | --- |
| Broker | Windows sign-in or the Start menu | Tray icon, keyboard hook, reads Explorer's selection, Settings and Guide. Never opens a file's content. |
| Preview worker | the broker | Routes selections and renders ordinary previews. If it crashes, the broker starts another one. |
| Protected renderer (`--protected-worker`) | the preview worker | Read-only snapshots of the marked files the user moves through, one at a time, or of a confirmed numbered sequence. |
| Quick Edit (`--edit <file>`) | the preview | One process per editor, so its memory is gone when it closes. |
| Thumbnails (`--thumbs`) | `PlutoThumbs64.dll` in Explorer | Draws Explorer's thumbnails. Ends after 20 idle seconds. |
| Jobs (`--job <action> <files>`) | the Quick actions menu | Convert, resize, merge and so on without a window. |

Workers live in a job object of the broker, so nothing stays behind when Pluto exits. Quick Edit is let out of it on purpose.

### Protected previews

The coordinator checks metadata off the UI thread before selecting a renderer. A single file with a `Zone.Identifier` stream takes this path. So does every file for those who kept the 1.0.1 setting, which is no longer shown or exported. Other files, grids, Explorer thumbnails, jobs, Quick Edit and the developer test commands run outside it. The [security policy](../SECURITY.md#protected-preview) says the same for users. `src/app/app_protected.cpp` stages just the default file stream and any required bundled engine in a new temporary directory. The original file and directory ACLs are unchanged. The child receives a fresh package identity, no network capabilities, four inherited handles and a limited environment. That includes the settings for look, window, playback and shortcuts (`kGiven`), because it cannot read `pluto.ini`. A nested job caps memory at 2 GiB and forbids child processes. The input can be 1 GiB at most, and a confirmed numbered sequence 10,000 files. Isolated sequences use the Windows codecs for PNG, JPEG, BMP, TIFF and supported WebP frames. Those that need a converter stay unavailable.

One child serves one browsing session (`protected_view::Session`). For the next marked file the coordinator puts a copy in a new subdirectory, tells the child and deletes the previous copy once the child has let go of it. The four handles are all there is between the two: a section the child can only read (path of the copy, file times, window place, position in the list), a section it can write with a few numbers (which file is drawn, how often Next and Previous were pressed, a book's page) and an event each way. The numbers never name a file. Next and Previous count only while the child's window is in front and the user has just used the keyboard or mouse. A sequence, and every file for those who kept the 1.0.1 setting, gets its own child. Because the child is shared, a file that takes it over could read the marked files shown after it in the same preview.

The window that shows the next file, protected or not, only appears once it is drawn, over the one it replaces (`PreviewHost::TakeOverFrom`). Until then the last picture stays (`src/core/host_nav.cpp`). An ordinary picture the user will probably reach next is read ahead in the worker, never a marked one.

The worker keeps at most one temporary copy of each bundled preview engine (PDF and media) for repeated requests. Its file is held without write or delete sharing. Each reuse checks the source identity, size and timestamp and replaces the access list with the new profile, user and SYSTEM. This copy is discarded on engine changes or worker shutdown.

Closing the preview ends the child. An ordinary file in between only hides it, for two minutes at most. The coordinator normally removes the temporary files and profile after the renderer exits. Forcibly terminating the coordinator may leave temporary data behind. Only four fixed renderer exit values can request a handoff (Edit, Open, Open with and Show in folder). Previous and Next step through the coordinator's own Explorer list, including updates received after launch. The coordinator independently observes the Edit shortcut or a primary-button click on Edit in the foreground renderer. It checks the original file identity again before handoff. An exit code alone still requires confirmation, as does Play image sequence. It ignores stale results and accepts no path or command line from the renderer. Quick Edit runs separately on the original. Sequence playback gets a new isolated copy of the matching frames and a generated manifest, with no child processes. For dependency provenance see [the version inventory](../third_party/VERSIONS.md).

## Folders

```
src/app         wWinMain, the broker and worker, command line switches
src/core        preview window (host), previewer contract, settings, shortcuts, storage, updates
src/ui          drawing kit: theme, buttons, sliders, menus, dialogs, flyouts
src/shell       keyboard hook and Explorer's selection, Open and Save windows, other file managers
src/shellhook   the small DLLs that work inside other programs' Open and Save windows
src/media       video and audio (libmpv), waveform, music analysis
src/image       pictures, zoom, Photoshop, EXR, text in pictures, CAD drawings, Lottie, FITS, Aseprite
rust            the renderer for complex SVG drawings (resvg), linked into Pluto.exe
src/docs        PDF (PDFium), text, code, Markdown, tables
src/files       archives, fonts, folders, shortcuts, Office, books, mail, calendars, SQLite, programs, Windows' own preview
                handlers, the details card
src/model       3D models: loaders, Blender files, renderer
src/project     Premiere Pro, After Effects, templates, PureRef, Houdini
src/unreal      Unreal Engine assets
src/edit        Quick Edit: one editor per kind of file
src/thumbs      Explorer's thumbnail handler
src/tray        tray icon, Settings, Guide, welcome tour, crash reports, the daily check for a new version
src/setup       PlutoSetup: install, update, move, repair, remove
installer       builds and checks the setup
third_party     headers and licenses; tools/fetch-deps.ps1 adds the binaries
tools           test suites and test data
```

`build.ps1` compiles every `.cpp` in a module's folder and defines `GLIMPSE_WITH_<MODULE>`. Glimpse was the app's first name. The C++ namespace and these macros kept it. There is no project file to keep in step.

## SVG drawings

`src/image/img_svg.cpp` draws simple files with Direct2D on the GPU. Direct2D leaves out text, style sheets, filters, masks and more without an error, so `img_svg_full.cpp` looks through the file first and gives everything with such parts to resvg, for the preview, the thumbnail and Copy alike. `rust/pluto_formats` is that renderer behind five C functions (`src/image/pluto_formats.h`): bytes in, pixels out. It has no access to files or the network, asks C++ for fonts, and turns a panic into an error code.

## Previewers

The contract is in `src/core/previewer.h`. A module registers a `PreviewerDesc`: a name, a priority, a `match` function, a factory, and the category, extensions and text that the Guide and Settings > File types show.

For a file, the host takes every previewer that matches, best priority first. One that can't show the file calls `host.Fail(reason)`, and the next one gets its turn. The details card matches everything and comes last.

| Priority | Who |
| --- | --- |
| 100 | a dedicated reader (pictures, PDF, projects, 3D) |
| 90 | video and audio |
| 60 | text, Markdown, SQLite, archives, fonts, folders |
| 50 | Windows' preview handlers |
| 45 | reading views: Office documents, Outlook messages, rich text, contacts |
| 40 | unusual pictures through FFmpeg, the picture a design program saved in its file |
| 10 | anything that turns out to be text |
| 0 | the details card |

A category can be switched off in Settings > File types. `SwitchedOff()` in `src/core/registry.cpp` decides what that means: neither its own previewer nor Windows' handlers nor the text check take the file. Windows' handlers for Office types are a separate choice (`office.handlers`) and off from the start.

Rules for a previewer:

- `Open` returns within 5 ms. Work goes to `Async()` (any worker) or `AsyncSta()` (the shell thread). Check `Cancelled()` in loops: the arrow keys can go through 30 files a second.
- Decode at the size that is shown. Decode again when someone zooms in.
- Free big buffers in `Close()`. An idle Pluto should be small.
- Give `SaveView` and `RestoreView` the zoom, page or position. When the open file is saved again, the host opens it once more and hands the view back.
- Keys are named actions from `src/core/keymap.h`, never fixed codes, so people can change them.

### When the open file changes

`src/core/host_live.cpp` asks for the size and time of the open file every 0.7 s (every 3 s on a network drive) while the preview is visible. It doesn't watch the folder, so the folder can still be renamed and a USB drive removed. Once the file has stopped changing it is opened again. The old picture stays until the new one is ready, and also when the new file can't be read.

## Explorer thumbnails

`src/core/thumb_types.h` is the one table: which types, which group in Settings, how each is drawn. Types without a group are drawn for Pluto's own grid and folder lists but never registered with Windows. `src/core/thumb_reg.h` works out what to register. By default it only fills gaps. A type that another program draws is taken over only when someone chooses **Always use Pluto**, the earlier provider is noted, and turning it off or uninstalling gives it back.

`PlutoThumbs64.dll` is small and draws nothing. It asks a `Pluto.exe --thumbs` process over a pipe (`src/core/thumb_server.cpp`), so a damaged file can't take Explorer down. Work waits in lanes: 3D models and PDF pages one at a time, FFmpeg up to a quarter of the cores, the rest beside them. The newest request goes first, because that is what is on screen. A picture that was just drawn answers for smaller sizes too.

Readers for covers, posters and saved pictures are written by hand and check every length. `tools/readers/fuzz.ps1` runs them on damaged files with AddressSanitizer. Run it after changing one.

## Editors

`src/core/editor.h` is the contract, `src/edit/edit_shell.h` the window they all share. Saving goes through `EditSaveStage` in `src/edit/edit_save.h`: write to a hidden folder beside the destination, then publish in one step. A new name never replaces a file, and replacing the original asks first and checks that it hasn't changed. If that last step fails, the stage stays as a recovery copy.

The video editor's preview and its export use the same timeline and the same sums. When you change how a picture looks, change both and run `video-editor`; it compares them.

## Being polite on a busy PC

- Never take the focus, synthesise input or run code in another program's thread while someone is dragging or has a menu open (`ForegroundGestureActive()`).
- What a person waits for runs at normal priority. Exports, waveforms and thumbnails run below it.
- A worker never starts a thread and waits for it: new threads can wait for seconds during a render. `RunParallel` shares the work and only waits for helpers that began.

## Settings

`pluto.ini`, beside the exe if that folder is writable, else in `%LOCALAPPDATA%\Pluto`. `CfgSet` changes memory at once and a single writer saves it. Each key is listed in `src/core/prefs.cpp`, either as exported or with the reason why not; `test_prefs.py` fails when one is missing. Everything Pluto keeps on disk has a row in `src/core/storage.cpp`.

## Updates

`src/core/app_update.*` reads the release, `src/tray/tray_update.*` decides when. Once a day Pluto fetches `pluto-update.txt` from the latest release. It's one small file with a version, size, SHA-256 and signature. Nothing is installed until someone clicks **Update now**. Then the setup is downloaded, checked and run silently: it closes Pluto, replaces the files as one step and starts the new version. If anything fails, the old version stays. [releasing.md](releasing.md) has the other half.

## Testing

`Pluto.exe --snap <file> <picture.png>` opens a file without Explorer, saves what it shows and exits. With `--script "step;step"` it also clicks, types and drags, inside its own window only. `src/core/script.cpp` lists the steps.

```powershell
$p = Start-Process build\Release\Pluto.exe -ArgumentList '--snap "C:\test\file.png" "C:\test\out.png" --out "C:\test\result.txt"' -Wait -PassThru
$p.ExitCode   # 0 shown, 2 never ready, 1 error
```

`tools\test-all.ps1` runs every suite with a time limit. `src\tray\tools\build-appwin-harness.ps1` builds a test program for Settings, the Guide and the tray menu.

The look of everything is described in [DESIGN.md](../DESIGN.md).

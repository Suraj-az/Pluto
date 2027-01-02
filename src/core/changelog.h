// Pluto - what changed in each version, newest first. Shown by PlutoSetup and by Settings > Changelog.
// Add an entry here for every new version (the setup shows the list from this file). Within a version, the change people
// notice most comes first, then smaller improvements, then fixes. tools/test-changelog.py keeps released entries as they are.
#pragma once
#include <string>
#include <vector>

namespace glimpse {

struct ChangelogEntry {
    const wchar_t* version;
    const wchar_t* date;
    std::vector<const wchar_t*> items;
};

// Does `version`, as an installed Pluto.exe reports it, name this entry? "2.7.1.0" is 2.7.1. Anything else that is not just
// two to four numbers ("", "unknown", "2.7.1-test") names none.
inline bool IsVersion(const ChangelogEntry& e, const std::wstring& version) {
    auto read = [](const wchar_t* s, int (&v)[4]) {
        int n = 0;
        for (;;) {
            if (*s < L'0' || *s > L'9' || n == 4) return false;
            for (; *s >= L'0' && *s <= L'9'; ++s) if ((v[n] = v[n] * 10 + (*s - L'0')) > 65535) return false;
            ++n;
            if (!*s) return n > 1;
            if (*s++ != L'.') return false;
        }
    };
    int a[4]{}, b[4]{};
    if (!read(e.version, a) || !read(version.c_str(), b)) return false;
    for (int i = 0; i < 4; ++i) if (a[i] != b[i]) return false;
    return true;
}

inline const std::vector<ChangelogEntry>& Changelog() {
    static const std::vector<ChangelogEntry> c = {
        {L"2.1.0", L"2 January 2027", {
            L"Large logs and CSV or TSV tables open faster by loading rows in the background. Large Excel workbooks open on the saved sheet first.",
            L"Pluto frees more memory after you close a preview. It clears large folder and image sequence lists and can release unused graphics memory.",
            L"Hold an arrow key for smoother browsing. Pluto prioritizes the file you land on, even when you quickly change direction.",
            L"See details sooner when you zoom or pan in a large PDF. Pluto sharpens the visible area first.",
            L"Turn on Hold to preview in Settings to close a preview when you release Space after half a second. A quick tap still leaves it open.",
            L"Choose Follow Explorer selection in the preview menu or press Ctrl+Shift+F. Change the shortcut in Settings.",
            L"View supported pictures, PDFs and text attachments inside saved EML and Outlook MSG messages.",
            L"Wrap long lines beside the zoom controls in Quick Edit, or use the horizontal scrollbar to read a single long line.",
            L"Preview embedded artwork in EPS, EPSF and EPSI files, embedded pictures in Mamiya MEF photos and slides in classic PowerPoint templates (.pot).",
            L"Look inside CRX, IPA and XAPK packages and EAR, EGG, PYZ, SNUPKG and WAR archives.",
            L"Browse ISO 9660 disc images saved as .img and see the files listed in a torrent without connecting to peers.",
            L"Open .vcard contacts, .ifb calendar availability and .mkdn Markdown files.",
            L"See signer details included in .p7s files and check available Windows signatures for supported local programs offline.",
            L"If editing stops unexpectedly, Pluto closes media helpers and retries cleanup of busy temporary files the next time you edit.",
            L"Compressed 3D models (Draco) open with a newer, safer reader. Damaged ones are refused.",
        }},
        {L"2.0.0", L"31 December 2026", {
            L"Edit video on a full-width timeline. Trim, split, add media and change the project duration right above your clips.",
            L"Select a clip, layer or title to see its settings. The timeline keeps your selection in view as you zoom and scroll.",
            L"Save editable video and audio drafts under Project. Export copy shows the range, length and quality of the file you are about to make.",
            L"Edit sound on one waveform. Adjust trim points, check recording levels and export a selection or the whole mix.",
            L"The picture editor puts the selected object and clipboard first. Open Export to save a project, make smaller copies or combine pictures into a PDF.",
            L"Switch between Pages, Mark up, Fill, Find pages and Export in the PDF editor. See which pages you are changing before you move or extract them.",
            L"More room for spreadsheet cells. Open formatting, insertion or search tools when you need them.",
            L"CSV editing separates import and cleanup from output settings. See when a saved file will include hidden rows.",
            L"Keep writing, display and file options separate in the text editor. Check which subtitle cues will shift before applying a timing change.",
            L"Browse and extract archive entries together. Switch to Edit to change the contents and review unsaved work.",
            L"Shorter preview menus group related commands. Keep Edit in reach in narrow windows and remember window position and size independently.",
            L"Clearer keyboard focus, shortcut hints and control names for screen readers. The Guide follows your shortcuts and groups file types under Supported files.",
            L"Setup explains which preferences will be kept. About distinguishes the installed version from the result of the last update check.",
            L"Audio files with cover art stay in the audio player instead of opening as videos.",
        }},
        {L"1.9.0", L"31 December 2026", {
            L"Preview pictures and text inside archives as you move through the file list. In ZIP files, Pluto opens the exact entry you select even when two entries have the same name.",
            L"Explore point clouds in XYZ, PTS and ASCII PCD files. Large scans use a sample of the points to keep the view responsive.",
            L"Preview basic Draw.io diagrams and follow GPX and KML routes offline.",
            L"Undo a batch rename after closing the editor. You can choose to keep an encrypted record of the last batch on this PC for up to seven days.",
            L"Office puts corrections for the current passage first and hides unnecessary navigation in single-passage documents.",
            L"The 3D editor groups dimensions and scale together. Choose a scale factor and apply it when you are ready.",
            L"More room for font samples, clearer shortcut destinations and a warning when a filter hides files that will be renamed.",
            L"One Info panel shows common properties and technical details. Both I and Shift+I open it.",
            L"Appearance is easier to find in Settings. Expand thumbnail preferences to choose which file types Pluto handles in Explorer.",
            L"Find hardware decoding under Performance and see how much space clearing the cache can free while keeping your edits.",
            L"See which features need repair first and choose what to include before reviewing a support report.",
            L"Switch between videos with less waiting. Pluto skips extra checks for clips you pass over quickly.",
            L"More reliable previews when switching File Explorer tabs and browsing folders on different drives.",
            L"Setup keeps the celebration inside its window to avoid covering the desktop on some displays.",
        }},
        {L"1.8.0", L"29 December 2026", {
            L"EXR layer playback. Switch between render passes while playing an EXR image sequence, without losing your position. Copy or save frames from the selected layer.",
            L"Improved EXR compatibility. Multipart EXR files can now display readable layers even when other layers use unsupported compression.",
            L"Audio waveforms now work in protected previews, including files downloaded from the internet.",
            L"Faster repeated previews of downloaded files, with less background work when closing and reopening previews.",
            L"More reliable arrow-key navigation when browsing quickly through folders containing different file types.",
            L"Improved file detection across local drives, including drives containing another Windows installation.",
            L"More reliable Space-to-preview behaviour when working with multiple File Explorer tabs.",
            L"Image sequences automatically adjust memory usage and buffering to keep playback smooth on slower or heavily loaded computers.",
            L"Switch between Preview and Source in Markdown and CSV or TSV tables. Copy the original text from the bottom bar, or toggle word wrap in text and code files.",
            L"Fixed a jumping scrollbar in Markdown files with tall tables and short headings.",
            L"Faster thumbnail generation for Office documents without embedded cover images.",
            L"Faster saving of smaller images while other applications are using the CPU.",
            L"Damaged and unsupported image files display their file information more quickly.",
            L"The Open With menu remembers recently loaded application lists for faster access.",
            L"Opening Pluto while it is already running now opens Settings.",
            L"Launching Pluto manually displays a notification confirming that it is running in the background. Automatic startup remains silent.",
            L"Fixed a white flash when opening Settings and Guide.",
            L"Improved automatic update checks after waking the computer from sleep or reconnecting to the internet.",
            L"Fixed video editor playback issues around empty sections of the timeline.",
            L"Improved temporary file cleanup when navigating between locked or unavailable files.",
            L"Additional improvements to memory management, background processing and overall stability.",
        }},
        {L"1.7.0", L"25 December 2026", {
            L"The arrow keys move from file to file without reloading the preview, also for downloaded files. The picture stays until the next one is ready, and the next picture is read ahead",
            L"Previews of downloaded files follow your settings: theme, accent colour, volume, autoplay and changed shortcuts",
            L"Unsaved edits are safer. Windows waits when you sign out or restart, and text you are still typing counts when you save or close",
            L"Files opened from inside an archive stay available: edit one and choose where to save it, copy it or open it in another app",
            L"WebP and AVIF pictures and photos from many cameras save again in the picture editor, with the right colours",
            L"Lossless video cuts keep the right part for camera and broadcast files (M2TS, TS, MKV), and added music plays to the end",
            L"Closes several ways a crafted file could crash the preview, start a program or make Pluto open another file or a web address",
            L"When a file can't be shown, the card says why: empty, damaged, too large, on a network location or not supported",
            L"Find scrolls to the result inside long code, paragraphs and tables, and the current result is easy to see in the dark theme",
            L"Drop-down lists in Settings and the editors open over their control, like the ones in Windows Settings",
            L"Settings and Guide follow the text size you set in Windows",
            L"Archive and folder lists, and links in Markdown, work from the keyboard. Screen readers can read what a preview shows",
            L"Boxes in the editors' side panels have a real cursor, and the text, subtitle and table editors have a right-click menu",
            L"Replacing a file no longer drops the other pages of a TIFF, the links and permissions of a TAR or the comment of a ZIP. Pluto keeps them or offers a copy",
            L"Find, page and zoom bars fit in narrow windows",
            L"Music keeps its cover picture when you trim it, and DVD and DV video keeps its shape",
            L"Compress says when a file is already small instead of making it bigger",
            L"Unpacked files keep the mark that they came from the internet, so Windows still checks them",
            L"Large Markdown tables, deeply nested JSON, damaged PDF pages and far-away CAD hatches no longer slow Pluto down",
            L"Pluto can be uninstalled from any drive, and Setup continues after a power cut during an update",
        }},
        {L"1.6.0", L"24 December 2026", {
            L"CAD drawings (DXF) open with their layers, layouts and colours, and get thumbnails in Explorer. Zoom in as far as you like, hide layers and choose a dark or light background",
            L"What you cover in a PDF can be removed for good. The new copy holds only pictures of the pages, so nothing hidden is left in it. Pluto checks the copy before saving it",
            L"Large video clips scrub smoothly while you edit. Pluto makes a small temporary copy when a clip is slow, and exports always use the original",
            L"Less hiss, fan noise and hum in the audio editor: choose Light, Medium or Strong and listen to before and after",
            L"Search the Guide. Type what you want to do or a file type, and go straight to it",
            L"Everything works from the keyboard, and screen readers can read every window. F6 goes to the next part of a window, Tab to the next control",
            L"Windows contrast themes are followed in every window, with solid backgrounds and readable text",
            L"Try the styles and axes of a variable font, such as weight and width, next to its default",
            L"Clean rows in a table works with a filter on, for the rows shown or for all rows",
            L"If Pluto or Windows stops in the middle of a save, the next start finishes it or brings the earlier version back",
            L"Answers in a filled PDF form show in every reader, and web links on those pages stay",
            L"GLB copies keep the position and repeat of their textures. The export review lists what a format can't hold",
            L"The video preview while scrubbing shows the same frame as the export. Exports no longer drop the last frame of a slowed layer",
        }},
        {L"1.5.0", L"24 December 2026", {
            L"Old Word and PowerPoint files (DOC, PPT, PPS) open without Office. Documents show their headings, lists, tables, pictures and notes, presentations their slides. Select, search and copy the text",
            L"Vector animations play: Lottie, dotLottie and Telegram stickers. A JSON file that holds an animation plays too, and right-click brings back its text",
            L"COLLADA (DAE), 3DS and OFF models open, with thumbnails in Explorer. You can measure any 3D model between two points and look at single parts of it",
            L"G-code shows what the machine will do: 3D prints layer by layer, milling programs line by line. Drag the slider to go through it",
            L"Aseprite sprites play with their layers, timing and tags. Pause any animation with K and step through its frames with , and .",
            L"Programs and installers are back on the simple details card, with everything the newer page showed",
            L"FITS, HDR and EXR pictures that looked black or washed out are easy to see. Choose a stretch or exposure at the top left. For FITS and HDR, point at a pixel to read its value",
            L"More picture types open: Sigma, Olympus and Kodak camera files, Mac icons, animated cursors and Windows metafiles (EMF, WMF)",
            L"The Info panel of a 3D model lists the files it uses and what is missing. Motion Graphics templates name the fonts this PC doesn't have",
            L"Text in capital letters shows accents correctly in Word, PowerPoint, OpenDocument files and books",
        }},
        {L"1.4.0", L"23 December 2026", {
            L"The Excel editor is new. You edit in the same sheet the preview shows: type values and formulas and see the results at once, copy, fill, format and merge cells, insert and delete rows and columns, find and replace. Charts, pivot tables and macros stay in the file as they are",
            L"Books open to read, not only as a cover: EPUB, Kindle (MOBI, AZW, AZW3) and FictionBook, with chapters, notes and pictures. Books locked by a shop show their details",
            L"Comic books (CBZ, CBR, CB7, CBT) open page by page. Show two pages at a time or read from right to left",
            L"Pluto can bring books, comics and PDFs back to the page you left. Tick Remember page in the More menu. It is off until you do",
            L"Pictures from GIMP (XCF) open with their folders, masks and blend modes. Right-click > Show layer shows one of them alone",
            L"Calendar files (ICS) and invitations inside e-mails show when an event is, there and in your own time, who is invited and how it repeats. Nothing is added to your calendar",
            L"JSON files can be shown as a tree with the path of every value. Jupyter notebooks show their notes, code and saved results",
            L"Long log files open at their end and new lines appear as they are written, without opening the file again",
            L"SQLite tables show 20,000 rows at a time instead of the first 200. The arrows at the top go through the rest",
            L"App packages such as APK, MSIX, DEB and RPM say what they are, their version and who made them. Programs and installers get a page of their own. Pluto reads them and never runs them",
            L"Certificates show who they are for, who issued them and until when they are valid. Private keys are never shown",
        }},
        {L"1.3.0", L"23 December 2026", {
            L"Excel files open as a real sheet. Click any cell to read its full value or formula, select and copy ranges, and switch sheets at the bottom. Colours, number formats, merged cells and column widths come from the file. Works for xlsx, xls, xlsb and ods",
            L"Word, PowerPoint and OpenDocument files show their formatting, pictures, tables and slides, without Office. Select, search and copy the text. Turn Office on in Settings > File types if it is off",
            L"Updates work again on connections where Pluto said to check the internet although it was fine. It now tries every address GitHub offers, continues broken downloads and only says you're offline when you are",
            L"Every file with sound shows its waveform, videos too. Recordings without a stated length and unusual channel layouts no longer come out empty, and long tracks draw sooner. Turn it off for videos in Settings > Video & audio",
            L"SVG drawings with text, style sheets, filters or masks look the way they do in a browser. SVGZ files open as well",
            L"Affinity, InDesign, Clip Studio Paint and Paint.NET files show the picture saved in them, in the preview and in Explorer",
            L"Colour palettes (ACO, ASE) show every colour with its name. Click one and press Ctrl+C to copy its HEX code",
            L"Try a colour look: a CUBE LUT opens on a test chart, before and after, with a divider to drag",
            L"E-mail files (EML) open as a clean reading view. Nothing in them is loaded from the internet",
            L"Krita and OpenRaster files list their layers. Right-click > Show layer shows one of them alone",
            L"Settings > General > Check a file explains why Explorer shows an icon instead of a picture",
            L"SQLite tables open in the same sheet view as Excel files",
            L"A document that needs a password says so. A damaged picture shows its details instead of an empty window",
            L"Newer SolidWorks files, older CorelDRAW files and archives with names in any language open correctly",
        }},
        {L"1.2.0", L"23 December 2026", {
            L"The open preview follows your work. Save, render or export the file again and Pluto shows the new version, with your zoom, page and playback position kept. Turn it off in Settings > General",
            L"Outlook messages, rich text and contact cards open as a clean reading view without Office",
            L"Krita, OpenRaster, Sketch, Adobe XD, Figma, Procreate, CorelDRAW, AutoCAD, SketchUp, 3ds Max, SolidWorks, FreeCAD, XMind, Pages, Numbers and Keynote files show the picture saved in them",
            L"Adobe Illustrator files open like a PDF when they were saved with PDF compatibility, which is the default. Others show the picture saved in them",
            L"Look inside SQLite databases. See each table and its first 200 rows. Right-click and choose Table to switch",
            L"More types open: comic books, tracker music, Flic animations, Amiga pictures and action camera videos",
            L"Explorer thumbnails for videos take about half the time, and folders full of 3D models and PDFs no longer leave icons without a picture",
            L"Video thumbnails skip black openings and show a film's own poster if it has one. Sound without a cover shows its shape",
            L"New thumbnail groups for design files and sound recordings, more video and picture types, and comic book covers. Pluto still only fills in types that no other program draws, unless you choose otherwise",
            L"Camera RAW files show the camera's own preview when Windows has no codec for them",
            L"Downloaded TGA, PCX, JPEG 2000, QOI and other less common pictures open in the protected viewer instead of showing only their details",
            L"Changing the icon size in Explorer reuses pictures Pluto has just drawn, so the folder fills sooner",
            L"A PDF page that is slow to draw shows what is ready instead of no thumbnail",
        }},
        {L"1.1.0", L"22 December 2026", {
            L"Read modern Word, Excel, PowerPoint and OpenDocument text files without installing Office. Right-click an Excel preview and choose Worksheet to switch sheets",
            L"Use Edit or your Quick Edit shortcut to open a downloaded file directly when Pluto can verify your input",
            L"Pluto checks TS, MTS and TSV files before opening them, so source code, tables and video recordings reach the right preview and editor",
            L"Switching between downloaded PDFs and videos can be faster. Each document still opens in a separate protected viewer",
            L"Arrow navigation is more reliable after interacting with a preview. A cached picture can appear while a large file is still opening",
            L"Thumbnails use fewer background jobs when your PC is busy or on battery power",
            L"Playback and export now use the same version of FFmpeg. The release includes matching media sources and build instructions",
            L"Seeking just after adding a video layer keeps the playhead on the selected frame instead of jumping back to the start",
            L"File types has a separate option for installed Office preview handlers. If you previously turned Office previews off, they stay off",
        }},
        {L"1.0.2", L"20 December 2026", {
            L"Quick Edit is back for marked downloads. Pluto isolates the preview automatically and asks before opening the original for editing",
            L"Choose Play image sequence in the More menu to look again for numbered frames. Pluto now recognises names such as shot_0001_beauty.png and starts on the selected frame",
            L"Use the arrow keys to move between files after zooming or clicking, including when switching between downloads and local files",
            L"Repeated previews of downloaded PDFs and videos can open faster",
            L"The Windows accent colour now fills the entire preview title bar. Keyboard selection stays in place when a menu opens under the pointer",
            L"If security software blocks a file, Setup stops retrying and shows which file was blocked and where to check the alert",
        }},
        {L"1.0.1", L"20 December 2026", {
            L"Protected preview opens marked downloads in a separate Windows AppContainer. Select All files in Settings to use it for other single-file previews too",
            L"Additional Windows security protections for Pluto, its Explorer helpers and Setup",
            L"Removed the old component downloader. Component repair still uses the matching Pluto installer",
        }},
        {L"1.0.0", L"20 December 2026", {
            L"The first public release: select a file in File Explorer, press Space and see it at once. Press Space again to close it",
            L"Previews for video, audio, pictures, PDF, text and code, Markdown, tables, archives, fonts, folders, 3D models and project files. Office documents can be turned on in Settings > File types",
            L"Quick Edit for the changes that don't need a big program: trim and join video, crop and mark up pictures, arrange PDF pages, edit text, documents, archives and more",
            L"Thumbnails in File Explorer for file types that Windows shows with a plain icon",
            L"Stays quick while the PC is busy, also during a render",
            L"Looks for a new version once a day and installs it when you choose Update now",
            L"Free and open source under the GNU General Public License v3.0",
        }},
    };
    return c;
}

} // namespace glimpse

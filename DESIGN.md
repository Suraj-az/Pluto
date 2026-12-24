# Pluto design standard

The default look of every Pluto surface (preview window, pills, menus, Settings, Guide, editors, setup): a calm, native
Windows 11 utility following [Fluent 2](https://learn.microsoft.com/en-us/windows/apps/design/guidelines-overview).
It should feel like a Windows app that shipped with the OS. Code: `src/ui/ui.h` (Painter, widgets, `ui::Tok`),
`ui::MakeTheme` (colours), `core/previewer.h` (`Theme`).

## Principles
1. **Speed over looks.** Pluto must stay instant under heavy load. No effects of our own (no blur, no glow, no shaders), no
   timers while idle, no per-frame allocations beyond a brush, no extra memory at idle. If a detail costs anything, drop it.
   Materials are DWM's own system backdrops (Mica / Acrylic, see "Materials"): Windows draws them, we only leave the page clear.
2. **Quiet.** Neutral greys, hairline borders, almost no shadow. The accent is the only colour and appears only for the
   primary action and meaningful state (selected, on, focused, progress).
3. **Familiar.** Use the Windows patterns people already know: Settings-style navigation and cards, WinUI control looks,
   native menus, sentence case, Segoe UI Variable, Segoe Fluent Icons.
4. **Consistent.** One token per role. Never hand-pick a colour, size, radius or spacing when a token exists.

## Tokens
Colours come from `Theme` (filled only by `ui::MakeTheme`; `ui::CompleteTheme` derives the roles for a hand-built one).
Translucent roles are drawn over `bg` / `layer` / `card`.

| Role | Light | Dark | Use |
|---|---|---|---|
| `bg` | #F3F3F3 | #202020 | window / page |
| `layer` (= `panel`) | #FBFBFB | #2B2B2B | title bars, nav pane |
| `card` | white 70% | white 5% | cards |
| `cardStroke` | black 6% | black 10% | card border |
| `control` / `Hover` / `Pressed` / `Disabled` | white 70% / F9F9F9 50% / 30% / 30% | white 6% / 8% / 3% / 4% | secondary button, field, combo |
| `controlStroke` | black 9% | white 7% | control border |
| `controlStrong` | black 45% | white 54% | unchecked toggle / checkbox outline, slider rail, scroll thumb |
| `subtleHover` / `subtlePressed` | black 4% / 2% | white 6% / 4% | icon buttons, list rows, nav items |
| `divider` (= `border`) | black 8% | white 8% | 1 px separators |
| `flyout` / `flyoutStroke` | #FCFCFC / black 9% | #2C2C2C / white 9% | menus, flyouts, tooltips, pills |
| `text` / `textDim` / `textDisabled` | #1A1A1A / #5F5F5F / black 36% | white / #C5C5C5 / white 36% | text |
| `accent` / `Hover` / `Pressed` / `Disabled` | Windows dark1 (or #1B5FDB) | Windows light2 (or #6FA8FF) | primary action, selection, progress: `ui::AccentFor`, see "Accent" |
| `textOnAccent` | white | black | text on accent |
| `focus` | black | white | 2 px keyboard focus ring |
| `canvas` | #E9E9E9 | #161616 | behind content in editors (picture, page, timeline); always opaque |
| `page` | = `bg` / transparent | = `bg` / transparent | what a window clears its page with: transparent only on a material (see "Materials") |
| `selection` | accent 16% | accent 24% | selected cells, text, thumbnails, type tiles |
| `rowAlt` | black 3% | white 3% | every other table row, gutters, side strips |
| `findHit` / `smoke` | yellow 75% / black 30% | yellow 38% / black 30% | found text / behind modal surfaces |
| `critical` / `caution` / `success` | #C42B1C / #9D5D00 / #0F7B0F | #FF99A4 / #FCE100 / #6CCB5F | status text, dots |

`ui::Tok` (DIPs): spacing `S1..S5` = 4 / 8 / 12 / 16 / 24; control height `Ctl` 32; radius `RadiusSm` 4 (controls),
`Radius` 8 (cards, flyouts, pills, overlays); icons `Icon` 16, `IconLg` 20; focus ring `Focus` 2; durations
`Dur` 150, `DurMax` 167 ms.
Type scale (Segoe UI Variable, regular body, semibold headings, sentence case): `Caption` 12, `Body` 14 (body strong = 14
semibold), `Subtitle` 20 semibold, `Title` 28 semibold. There are no other sizes in the UI (only document content: code, tables, pages).
Monospace is for content only, with `Theme::monoWeight`; paths, times and frame numbers use the UI font.
Theme setting: `AppUsesDark()` (core/config.h); the default is Match Windows, live. The setup always follows Windows (and uses
the default style and the Windows accent: it has no settings).

## Accent
- Default: **the Windows accent colour** (`accent.windows=1`), from HKCU `Explorer\Accent\AccentPalette` like WinUI: the
  *dark1* shade in light mode, the *light2* shade in dark mode. Off: one of 8 swatches (`ui::AccentSwatches`: Pluto blue
  #1B5FDB / #6FA8FF, Sky, Iris, Orchid, Rose, Orange, Green, Teal - each a light-mode / dark-mode pair) or any `accent=#RRGGBB`
  (dark mode uses it mixed 35 % towards white).
- Readability is enforced, whatever the source: in light mode the accent is darkened until white text on it reaches 4.5:1
  (luminance <= 0.183), in dark mode lightened until black text reaches 4.5:1 (>= 0.175). `textOnAccent` stays white / black.
- Everything derived (hover, pressed, selection) follows from `accent` in `CompleteTheme`. High contrast uses the system
  highlight instead. Changes are live: `WM_SETTINGCHANGE "ImmersiveColorSet"`, `WM_DWMCOLORIZATIONCOLORCHANGED`, Settings.

## Materials
One policy, in `ui::BackdropFor(WindowRole)`: the material is chosen by what a window is for, and it is always the OS's own -
`DWMWA_SYSTEMBACKDROP_TYPE` (Windows 11 build 22621+). Never imitate it with opacity, blur, gradients or a wallpaper image.
| Role | Windows | Material |
|---|---|---|
| Main | Settings, Guide, Quick Edit, welcome tour, setup, the preview's title bar | Mica (`DWMSBT_MAINWINDOW`) |
| Tool | job progress, the setup's changelog | Mica |
| Dialog | `ui::ShowDialog` | solid - clarity and predictable contrast |
| Transient | menus, drop-downs, flyouts | Desktop Acrylic (`DWMSBT_TRANSIENTWINDOW`) |
- Mica Alt (`DWMSBT_TABBEDWINDOW`) is for a real document tab strip in the title bar; Pluto has none, so it is unused.
  Acrylic never goes on a long-lived window.
- Setting `style=mica|solid` (Settings > General > Appearance > **Transparency effects** on / off; a drop-down until 3.0). The old
  `glass` value reads as on; there is no strength slider.
- Solid (same tokens, spacing and hierarchy, no layout change) when: the switch is off, before Windows 11 22H2, Windows'
  Transparency effects are off, a contrast theme is on; Acrylic also in energy saver. `ui::MaterialReason()` says why (Settings
  shows it). Inactive windows: DWM's own neutral Mica.
- **On a material (chrome)**: the page is cleared to transparent; bars and panes are WinUI's LayerFill (light white 50 % /
  dark #3A3A3A 30 %); cards keep their fill; text is grey-scale antialiased (ClearType needs an opaque background).
- **Always opaque (content)**: canvases, pictures, pages, documents, timelines, video, 3D, the player / zoom control pills,
  previewers' own windows.
- How a long-lived window opts in: `MakeTheme(dark, dw, WindowRole::Main)` (or `true`) for its chrome, `ApplyWindowLook(hwnd,
  theme)` after every theme change (false = DWM refused: rebuild solid), a premultiplied target (HWND render target, or a
  composition swap chain + DirectComposition for flip-model windows), `Clear(theme.page)`, and `IsLookChange` in the window
  procedure. Captures for tests clear with `bg`.
- How a transient popup opts in: a `WS_POPUP` with `WS_EX_LAYERED` and `CS_DROPSHADOW`, `ApplyTransientLook(hwnd, dark)` (small
  round corners, Acrylic, frame over the whole window; Windows draws the material, border and shadow), rows drawn with the
  `WindowRole::Transient` theme into a premultiplied DIB and copied with `PresentPopup` (also on `WM_PAINT`). When it returns
  false the popup is the solid layered window with our own shadow margin. Intro: `PlacePopup`
  moves and fades the finished popup as a whole. Show it at 0, draw it, then start the clock: what is drawn into a hidden window
  is lost, and the bare material would flash. `src/ui/tools/test-menu-motion.ps1` records the frames.

## Logo
The Pluto mark (make-icon.ps1: rounded tile with a top-left -> bottom-right gradient, a translucent white window behind a solid one,
the gradient "lens" from 48 px) is drawn **in the accent colour** wherever Pluto shows it at runtime: tray icon (paused stays grey),
window icons (`ui::SetWindowLogo`, called by `ApplyWindowLook`), About card / Guide header, the tour, the setup, menus.
- Colours: `ui::LogoColorsNow()`. Windows accent -> its palette's light2 -> accent; a swatch / custom colour -> the accent made a little
  brighter, the light end lighter and turned ~14 degrees towards yellow (as #4FB3FF -> #1E5EFF is to Pluto blue, which stays exact).
  Clamped so the white mark reads and the tile shows on a dark taskbar.
- Pixels: `ui::RenderLogo` (CPU, 4x4 samples, mark snapped to whole pixels up to 24 px like the .ico); `LogoIcon(px)` caches HICONs
  per (colours, size); `LogoBitmap(rt, px)` for D2D. Live on every look change. The exe's file icon (Explorer, Start) stays Pluto blue.

## Icons
- Segoe Fluent glyphs at `Tok::Icon` 16 (buttons, menus, toolbars) or `Tok::IconLg` 20 (setting rows, cards, nav).
- **Leading icons of a row or card are centred vertically on it** (also for multi-line cards, like Windows 11 Settings), in one 24 DIP
  column at the card's left padding (16); status dots and step badges sit in the same column. Done once in the shared components
  (`AppWindow` rows / text cards, `Painter::NavItem`, `ListRow`) - never per call site.
- Glyphs are drawn in their em box (`Painter::Glyph` centres the box), which is how Fluent icons are optically centred; check a new glyph
  with `appwin_harness glyphs <png> <hex>...` (renders it at 16 / 20 with the box and centre lines) before using it.
- No exact glyph exists: draw it (`Icon::WindowsLogo`: the four-pane Windows mark, pixel-snapped). 0xE782 is not a Windows logo.
- Menus: `IconOf` gives every command its icon by its words (tray: Pause / Resume, Welcome tour, Check for updates, Settings, Guide, Exit).

## Motion
`animations=auto|on|off` (default: Windows' "Animation effects"). `ui::AnimationsEnabled()` is the single switch; off = every
transition jumps. All motion is subtle and fast: **<= 167 ms, ease-out** (`ui::Anim`, `ui::EaseOut`), opacity plus a small
move, never a bounce or a scale beyond 2 %.
| Where | What |
|---|---|
| Menus, drop-downs, flyouts | the whole popup fades in + 8 DIP slide towards where it opens, 100 ms (`Tok::DurMenu`) |
| Dialogs | content fades in and grows 0.98 -> 1 |
| Settings / Guide page change | fade in + 8 DIP rise; the nav pill glides |
| Info panel opening | content slides 24 DIP in from the right + fade |
| Hover, toggles, scroll bars | `Anim` fades (83-150 ms) |
| Setup opening | one square becomes two, then the logo moves up and the page fades in; once, 440 ms, any click or key ends it |
| Welcome tour | scene changes (260 ms); the scene-1 demonstration plays once (2.5 s); a preview grows out of its file (260 ms), a picture travels to the message (460 ms) |
Frames come from `ui::SetFrameTimer`: WM_TIMER once per display refresh, in step with the compositor clock / vertical blank,
only while something moves (`Anim::Running()`). Never drive animation with `SetTimer(15)` - the 15.6 ms system tick delivers
frames 16 or 31 ms apart and every transition judders. Easing that moves a fraction per tick uses `ui::SmoothStep(perTick, dtMs)`
so its speed doesn't depend on the frame rate. A D2D layer for opacity exists only during the transition.

## Components (ui::Painter)
| Need | Use |
|---|---|
| Page container | `Card` (radius 8, hairline); rows inside separated by `Divider` |
| Floating surface (menu, flyout, pill over media) | `Panel` (flyout fill, hairline, very light shadow) |
| Primary action (one per view) | `TextButton(..., BtnKind::Primary)`; the media play disc |
| Secondary action | `TextButton(..., BtnKind::Secondary)` (neutral + border) |
| Tertiary / toolbar | `IconButton`, `TextButton(..., BtnKind::Subtle)` |
| Removes something | `TextButton(..., BtnKind::Danger)` (uninstall); destructive menu items turn red by themselves |
| Button with an icon | `TextButton(..., kind, icon)`, width from `TextButtonWidth` |
| Link | `Link` (accent text, underline on hover) |
| On / off setting | `Toggle` (labelled On / Off to its left) |
| Choice list | `ComboBox` + `Menu::ShowDropDown`: opens over the control as in Windows Settings, the current choice exactly on it (36 DIP rows, filled row, 3 x 16 accent bar, fade only). A button that shows no choice opens a `Flyout` or `ShowDropDown(.., false)` beside it, with check marks |
| Several choices | `Checkbox` |
| Value in a range | `Slider` |
| Text entry | `TextField` frame (bottom accent line when focused) |
| Side navigation | `NavItem` (rounded fill + 3 px accent pill at the left when selected) |
| Progress | `ProgressBar` (determinate or indeterminate; drive `phase` only while visible) |
| Long content | `ScrollBar`, or `ScrollThumb` / `DrawScrollThumb` for a bar the view keeps itself (2 px line, 6 px on hover) |
| List row | `ListRow` (hover fill; selected = fill + accent pill, like `NavItem`) |
| Status word, count | `Badge` (neutral, accent, success, caution, critical, solid) |
| Key of a shortcut | `KeyCap` |
| Message to the user | the status line or a note in the window (never a message box); tooltips via `Tooltip` |
| Status | `SeverityColor` |

Cards: related rows share one card with separators (Settings, Guide, setup); never a card per row.
Title bar of the preview window: 48 high with 32 px controls; other windows use the Windows caption in the page colour.
Menus: icons come from the command's words (`IconOf` in ui/popup_menu.cpp), so the same command looks the same everywhere;
a check mark takes the icon's place. Overlay bars sit at the bottom centre; find bars at the top right.

States, always: hover, pressed, disabled (`textDisabled` / `controlDisabled`) and a 2 px `FocusRing` for keyboard focus
(set `focused` on the widget). Transitions use `ui::Anim` (see "Motion"). Icons are Segoe Fluent glyphs at 16 (20 for setting rows, cards and hero spots), placed as "Icons" says. High contrast: `MakeTheme`
switches to the system colours; do not add translucent-only visuals that vanish there.

## Strict rules
- No gradients, glow, blur of our own, heavy or coloured shadows. Elevation = hairline + (flyouts only) the faint `Panel` shadow.
  Mica / Acrylic only through DWM (`ApplyWindowLook` / `ApplyTransientLook`), only for the roles in "Materials", never behind content.
- No `D2D1::ColorF(` literals for UI chrome - use a `Theme` role. Literal colours are only for content (image canvases, crop
  overlays, file-type icons) and the OS close-button red.
- No hard-coded radii other than `Tok::RadiusSm` / `Tok::Radius`; no off-scale text sizes or spacings.
- Accent only for primary action and meaningful state. Status colours only for status.
- Sentence case everywhere ("Open with", not "Open With"). No exclamation marks, no decorative icons.
- Never show a message box; use `host.Fail` or the status line.
- Prefer native behaviour (system menus' look and keys, caption buttons, drag, wheel, IME).
- New colour needed? Add a role to `Theme` + `CompleteTheme` with its light and dark value, and a row to the table above.
- Native dialog windows (2.5: Compare two images, Find a quick action) are allowed only where standard edit / list controls give
  keyboard and screen-reader behaviour for free. They take the `Dialog` role through `ui::NativeDialogLook` (`ui/ui_native_dialog.h`:
  theme colours, `ApplyWindowLook`, re-theme on look changes) and never draw chrome of their own.
- Fallback and status: when a file can't be shown, the fallback card says why (`PreviewIssue`) and offers the next useful
  action; Quick Edit's primary action is Save a copy, Replace original always asks.

## Speed over looks (checklist before merging UI)
- Nothing draws while idle; animations stop when `Anim::Running()` is false and the owner stops its timer. The backdrop costs
  us nothing: DWM composes it (`--bench` unchanged with Subtle on).
- No new allocation per frame (brushes are one per `Painter`; text formats are cached process-wide).
- No new resident memory (no cached bitmaps for chrome, no extra windows kept alive).
- Open -> first pixel time unchanged (`Pluto.exe --bench`).

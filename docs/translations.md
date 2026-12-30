# Pluto interface strings

The first group covers Settings navigation, tray actions, common preview commands, selected editor and Setup actions, rename feedback and four Guide entries. Other labels still use English literals. There is no language selector or external language download.

## Changing a label

1. Add a stable, surface-prefixed ID and English text to `src/ui/strings.def`. Keep IDs stable when rewording. Use `msg::Get(msg::Id::SettingsStorage)` for display only.
2. For common menus, pass the ID to `Menu::Add` or use `msg::Append` with a unique numeric command. The item stores the ID for icon lookup and English script matching. Keep action identifiers, settings keys, file contents and release history separate.
3. Use `{count}` with `msg::Count`, or `msg::Plural` with a pair ending in One and Other. Supply both overrides together. Other plural rules will require a reviewed language-specific implementation.
4. Run `python tools/test-ui-catalog.py` and review touched surfaces for focus order, glyphs, keyboard shortcuts and clipping.

## Trying a translation locally

From a developer shell at the project root with a build directory, export the English reference, then copy the JSON file and edit values only. Omit untranslated IDs to keep the English fallback.

```powershell
python tools/ui-catalog.py --export build/english.json
python tools/ui-catalog.py --input build/review.json --emit build/review.def
python tools/ui-catalog.py --pseudo --emit build/expanded.def
```

The input is UTF-8. Use `--strict` to require full coverage. Keep line breaks, count fields and a unique tray accelerator. Use doubled ampersands for literal menu ampersands. The generator rejects extra or repeated keys and invalid fields. Inspect generated changes before compiling.

For a local rendering test, put the generated directory on the include path and define `PLUTO_TRANSLATION_FILE` as the quoted name of the generated file, e.g. `"expanded.def"`, consistently across translation units. Rebuild all consumers including Setup. Without that definition the build contains the English catalog only. Nothing is loaded from disk at runtime. Test an expanded build with light and dark themes, high DPI, narrow windows and the default English command scripts before reviewing any real language.

"""Exercise catalog validation and fallback without installing language packs."""
from pathlib import Path
import runpy

api = runpy.run_path(str(Path(__file__).with_name("ui-catalog.py")))
source = api["english"]()
check = api["check"]
check(source,source,True)
assert len(check(source,{"SettingsStorage":"Speicher"}))==len(source)-1
check(source, {"RenameDoneOne":"{count} element", "RenameDoneOther":"{count} elements"})
assert api["unique"]([("Example","quoted \"label\"")])["Example"]=='quoted "label"'
cases=[({},True), ({"Unknown":"unknown"},False), ({"RenameUndo":"Rename"},False),
       ({"RenameUndo":"{count} {count}"},False), ({"RenameDoneOne":"{count}"},False),
       ({"TrayGuide":"&Pause"},False), ({"TrayGuide":"Guide"},False), ({"SettingsStorage":""},False),
       ({"EditCancel":"Bad\nlabel"},False), ({"MenuClose":"\x00"},False), ({"MenuClose":"&Exit"},False)]
for values, strict in cases:
    try:
        check(source,values,strict)
    except ValueError:
        continue
    raise AssertionError(values)
try:
    api["unique"]([("a","a"),("a","b")])
except ValueError:
    print("PASS English fallback, plural pairs, control characters, accelerators and duplicate IDs")
else:
    raise AssertionError("Duplicate string ID")

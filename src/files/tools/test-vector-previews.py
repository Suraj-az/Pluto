"""End-to-end checks with local synthetic data. Usage: test-vector-previews.py Pluto.exe fresh-output-dir"""
import base64, ctypes, io, msvcrt, os, subprocess, sys, tarfile, warnings, zipfile, zlib
from pathlib import Path
from urllib.parse import quote
from PIL import Image, ImageChops

exe, root = [Path(v).resolve() for v in sys.argv[1:]]
root.mkdir(parents=True)
env = dict(os.environ, TEMP=str(root), TMP=str(root), PLUTO_TEST_NOLAUNCH="1")
log = (root/"checks.log").open("w", encoding="utf8")
def stalled(p, name):
    """Keep what a stuck Pluto was doing (its threads and the steps it had finished), then end it."""
    with (root/(name+".dmp")).open("wb") as f:
        k = ctypes.WinDLL("kernel32")
        k.OpenProcess.restype = ctypes.c_void_p
        h = ctypes.c_void_p(k.OpenProcess(0x1F0FFF, False, p.pid))
        ctypes.WinDLL("dbghelp").MiniDumpWriteDump(h, p.pid, ctypes.c_void_p(msvcrt.get_osfhandle(f.fileno())), 0x1000, None, None, None)
        k.CloseHandle(h)
    p.kill()
    out, err = p.communicate()
    raise AssertionError((name, "still running after 22 seconds", out.decode("utf8", "replace")[-1200:], err.decode("utf8", "replace")[-600:]))
def check(name, data, expected="", steps="", reject=None):
    f = root/name
    f.write_bytes(data.encode() if isinstance(data, str) else data)
    png = root/(name+".png")
    p = subprocess.Popen([exe,"--snap",f,png,"--timeout","13000","--script",
                          "size:900,600;wait:300;"+steps+";wait:300;expect:"+expected],cwd=root,
                         env=env,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
    try: out = p.communicate(timeout=22)[0].decode("utf8", "replace")
    except subprocess.TimeoutExpired: stalled(p, name)
    (root/(name+".log")).write_text(out,encoding="utf8")
    print(name, p.returncode, file=log,flush=True)
    assert p.returncode==0 and expected in out and "FAIL" not in out, (name,out[-1200:])
    if reject:
        assert reject not in out, (name, out[-800:])
    return Image.open(png).convert("RGB")

page = '''<mxGraphModel><root><mxCell id="0"/><mxCell id="1" parent="0"/>
<mxCell id="a" value="Hello &amp; welcome" style="rounded=1" vertex="1">
<mxGeometry x="0" y="0" width="150" height="70"/></mxCell>
<mxCell id="b" value="Second" style="ellipse" vertex="1">
<mxGeometry x="260" y="90" width="120" height="60"/></mxCell>
<mxCell id="c" source="a" target="b" edge="1"/></root></mxGraphModel>'''
encoded = base64.b64encode(zlib.compress(quote(page, safe="").encode())[2:-4]).decode()
diagram = '<mxfile><diagram name="Start">'+page+'</diagram><diagram name="End">'+encoded+'</diagram></mxfile>'
check("simple.dio", page, "2 shapes")
check("compressed.drawio",diagram,"Page 2 of 2","menu:Page 2  End;rclick:140,230;wait:250;wheel:450,300,120")
check("linked.drawio",page.replace("ellipse","image=https://invalid.invalid/"),"1 unsupported")
check("broken.dio","<mxfile><diagram>bad!</diagram></mxfile>",reject=" shapes ·")
check("dtd.dio",'<!DOCTYPE x [<!ENTITY x "test">]>'+page,reject=" shapes ·")
gpx='<gpx><trk><trkseg><trkpt lon="179.9" lat="0"/><trkpt lat="0" lon="-179.9"/></trkseg><trkseg><trkpt lat="1" lon="-179.8"/></trkseg></trk></gpx>'
check("islands.gpx",gpx,"2 segments · about 22.24 km")
check("walk.kml",'<kml><Document><LineString><coordinates>0,0,0 0,1</coordinates></LineString><NetworkLink><href>https://invalid.invalid/</href></NetworkLink></Document></kml>',"1 segment · about 111.19 km")
check("empty.gpx", "<gpx/>",reject=" segments ·")
check("other.kml", "<ordinary/>",reject=" segments ·")
xyz="0 0 0 255 0 0\n1 0 0 0 255 0\n1 1 1 0 0 255\n"
img=check("rgb.xyz",xyz,"3 of 3 points")
for color in ((255,0,0),(0,255,0),(0,0,255)):
    assert color in img.getdata(), color
rotated=check("rotate.pts","3\n"+xyz,"3 of 3 points","drag:300,300,475,300;wheel:445,300,120")
assert ImageChops.difference(img,rotated).crop((80,100,800,530)).getbbox()
pcd="VERSION .7\nFIELDS z y x\nSIZE 4 4 4\nTYPE F F F\nWIDTH 3\nHEIGHT 1\nPOINTS 3\nDATA ascii\n0 0 0\n1 2 1\nnan 3 3\n"
check("scan.pcd",pcd,"2 of 3 points")
check("truncated.pts","4\n"+xyz,reject=" of 4 points")
check("binary.pcd",pcd.replace("ascii","binary"),reject=" of 3 points")
check("dense.xyz","".join(f"{i%600} {i//600} {i%81}\n" for i in range(180000)),"150000 of 180000 points")
def archive(names=("one.png","two.png")):
    out=io.BytesIO()
    with zipfile.ZipFile(out,"w",zipfile.ZIP_DEFLATED) as z:
        for name,col in zip(names,("red","blue")):
            b=io.BytesIO()
            Image.new("RGB",(45,45),col).save(b,"PNG")
            z.writestr(name,b.getvalue())
    return out.getvalue()
im=check("pane.zip",archive(),steps="click:200,185;click:200,217;wait:700")
assert sum(1 for r,g,b in im.getdata() if b>230 and r<20 and g<20)>5000
# The second entry must be used for both the pane and full-size activation.
with warnings.catch_warnings():
    warnings.filterwarnings("ignore",message="Duplicate name:",category=UserWarning)
    dupe=archive(("dupe.png","dupe.png"))
im=check("duplicate.zip",dupe,steps="click:200,217;wait:700")
assert sum(1 for r,g,b in im.getdata() if b>230 and r<20 and g<20)>5000
im=check("activate.zip",dupe,steps="click:200,217;wait:350;dblclick:200,217;wait:1100")
assert "image.wic" in (root/"activate.zip.log").read_text(encoding="utf8")
assert sum(1 for r,g,b in im.getdata() if b>230 and r<20 and g<20)>1200
# Use the private drag destination and verify bytes, without touching the real clipboard.
dest=root/"drag"
dest.mkdir()
env["PLUTO_TEST_DRAG_DIR"]=str(dest)
check("drag.zip",dupe,expected="hdrop 1 path(s)",steps="drag:200,217,300,217;wait:2600")
with zipfile.ZipFile(io.BytesIO(dupe)) as z:
    assert (dest/"dupe.png").read_bytes()==z.read(z.infolist()[1])
del env["PLUTO_TEST_DRAG_DIR"]
# The name-only fallback cannot choose between two same-name TAR members.
tar=io.BytesIO()
with tarfile.open(fileobj=tar,mode="w") as z:
    for payload in (b"first",b"second"):
        entry=tarfile.TarInfo("dupe.txt")
        entry.size=len(payload)
        z.addfile(entry,io.BytesIO(payload))
check("dupe.tar",tar.getvalue(),"Tar archive","click:200,217;wait:350;dblclick:200,217;wait:350",reject="Plain text")
check("oversize.kml", "<kml><LineString><coordinates>"+"2,1 "*100001+"</coordinates></LineString></kml>",reject="about ")
print("PASS",file=log,flush=True)

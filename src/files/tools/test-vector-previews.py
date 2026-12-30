"""End-to-end checks with local synthetic data. Usage: test-vector-previews.py Pluto.exe fresh-output-dir"""
import base64, io, os, subprocess, sys, zipfile, zlib
from pathlib import Path
from urllib.parse import quote
from PIL import Image, ImageChops

exe, root = [Path(v).resolve() for v in sys.argv[1:]]
root.mkdir(parents=True)
env = dict(os.environ, TEMP=str(root), TMP=str(root), PLUTO_TEST_NOLAUNCH="1")
log = (root/"checks.log").open("w", encoding="utf8")
def check(name, data, expected="", steps="", reject=None):
    f = root/name
    f.write_bytes(data.encode() if isinstance(data, str) else data)
    png = root/(name+".png")
    p = subprocess.run([exe,"--snap",f,png,"--timeout","13000","--script",
                        "size:900,600;wait:300;"+steps+";wait:300;expect:"+expected],cwd=root,
                       env=env,capture_output=True,timeout=22)
    out = p.stdout.decode("utf8", "replace")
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
def archive():
    out=io.BytesIO()
    with zipfile.ZipFile(out,"w",zipfile.ZIP_DEFLATED) as z:
        for name,col in (("one.png","red"),("two.png","blue")):
            b=io.BytesIO()
            Image.new("RGB",(45,45),col).save(b,"PNG")
            z.writestr(name,b.getvalue())
    return out.getvalue()
im=check("pane.zip",archive(),steps="click:200,185;click:200,217;wait:700")
assert sum(1 for r,g,b in im.getdata() if b>230 and r<20 and g<20)>5000
print("PASS",file=log,flush=True)

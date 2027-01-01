"""Read mail attachments in place without launching any associated programs."""
import io
import os
from email.message import EmailMessage
from pathlib import Path
import subprocess
import sys
from PIL import Image
from type_samples import Storage

exe, work = map(lambda s: Path(s).resolve(), sys.argv[1:3])
work.mkdir(exist_ok=True, parents=True)
source = work / "mail"
source.mkdir(exist_ok=True)
env = dict(os.environ, PLUTO_TEST_DUMP_INFO="1", PLUTO_TEST_NOLAUNCH="1", PLUTO_TEST_CLIPBOARD="1")
def preview(mail, tag, steps):
    target = work / (tag + ".png")
    p = subprocess.run([exe, "--snap", mail, target, "--script", steps], env=env, capture_output=True, timeout=30)
    trace = (p.stdout + p.stderr).decode("utf8", "replace")
    (work / (tag + ".txt")).write_text(trace, encoding="utf8")
    assert not p.returncode and "original message" in trace, (tag, trace[-450:])
    return trace, Image.open(target).convert("RGB")
def pick(which):
    return f"menu:{which};rclick:150,160;wait:450"
def has_colour(im, red):
    small = im.resize((100,100))
    return any((r > 200 and g < 35 if red else g > 200 and r < 35) for r,g,b in (small.getpixel((x,y)) for x in range(0, 100, 4) for y in range(0, 100, 4)))

pic = io.BytesIO()
red = Image.new("RGB", (330, 180), "#ff0000")
red.save(pic, "PNG")
pdf = io.BytesIO()
red.save(pdf, "PDF", save_all=True, append_images=[Image.new("RGB", (330, 180), "#00ff00")])
parts = [("notes.txt", b"FIRST-ATTACHMENT", "text/plain"), ("notes.txt", b"SECOND-ATTACHMENT", "text/plain"),
         ("red.png", pic.getvalue(), "image/png"), ("pages.pdf", pdf.getvalue(), "application/pdf"),
         ("run.exe", b"MZ", "application/octet-stream"), ("nested.eml", b"nested", "message/rfc822"),
         ("../path.txt", b"outside", "text/plain"), ("broken.jpg", b"not a picture", "image/jpeg")]
eml = EmailMessage()
eml["Subject"] = "original message"
eml["From"] = "sender@example.invalid"
eml.set_content("only the message")
for name, data, kind in parts:
    a, b = kind.split("/")
    eml.add_attachment(data, maintype=a, subtype=b, filename=name)
(source/"test.eml").write_bytes(eml.as_bytes())
msg = source/"test.msg"
if msg.exists(): msg.unlink()
root = Storage.create(msg)
root.stream("__properties_version1.0",bytes(32))
for k, value in (("0037", "original message"), ("1000", "only the message"), ("001A","IPM.Note")):
    root.stream("__substg1.0_" + k + "001F", value.encode("utf-16-le"))
for i,(name,data,_) in enumerate(parts):
    st = root.storage(f"__attach_version1.0_#{i:08X}")
    st.stream("__substg1.0_3707001F", name.encode("utf-16-le"))
    st.stream("__substg1.0_37010102", data)
    st.stream("__properties_version1.0", bytes(8))
    st.close()
root.close()
many = source / "many.eml"
many.write_bytes(b"Subject: original message\r\nContent-Type: multipart/mixed; boundary=_p\r\n\r\n" +
    b"--_p\r\nContent-Type: text/plain\r\n\r\nonly the message\r\n" +
    b"--_p\r\nContent-Type: image/jpeg\r\nContent-Disposition: attachment; filename=oversized.jpg\r\n\r\n" +
    b"X" * ((12 << 20) + 1) + b"\r\n" +
    b"".join(f'--_p\r\nContent-Type: text/plain\r\nContent-Disposition: attachment; filename=part{i}.txt\r\n\r\nitem-{i}\r\n'.encode()
             for i in range(205)) + b"--_p--\r\n")
before = {p.name:p.read_bytes() for p in source.iterdir()}
for ext in ("eml","msg"):
    mail = source/("test."+ext)
    trace, _ = preview(mail, ext+"-plain", "wait:150")
    assert "FIRST-ATTACHMENT" not in trace and "only the message" in trace
    trace, _ = preview(mail, ext+"-text", pick("2. notes.txt")+";key:backspace;wait:100")
    assert "SECOND-ATTACHMENT" in trace and "FIRST-ATTACHMENT" not in trace and "only the message" in trace.split("SECOND-ATTACHMENT")[-1], ext
    trace, image = preview(mail, ext+"-pic", pick("3. red.png"))
    assert has_colour(image, True), ext
    trace, image = preview(mail, ext+"-pdf", pick("4. pages.pdf")+";"+pick("Next page"))
    assert has_colour(image, False) and "Page 2 of 2" in trace, ext
    # A message can open normally even when the restricted viewer lacks the PDF engine.
    subprocess.run([exe, "--isolation-test", mail], env=dict(env, PLUTO_TEST_ISOLATED_MAIL="1"),
                   check=True, timeout=40, capture_output=True)
    print("PASS", ext, "protected attachment, page 2", flush=True)
    trace, image = preview(mail, ext+"-bad", pick("8. broken.jpg"))
    assert "Back to message" not in trace
    trace, _ = preview(mail, ext+"-blocked", ";".join(pick(which) for which in ("5. run.exe", "6. nested.eml", "7. ../path.txt")))
    assert "Reading attachment" not in trace and "doc para = outside" not in trace
    print("PASS", ext, "body before decode, duplicate names, Back, image, PDF page 2, filtered and damaged parts", flush=True)
trace, _ = preview(many, "many", pick("1. oversized.jpg")+";"+pick("200. part198.txt"))
assert "206 ATTACHMENTS" in trace and "doc para = item-198" in trace and "part199.txt" not in trace
assert trace.count('status "Reading attachment') == 1
print("PASS bounded list, over-limit attachment and last accessible row", flush=True)
assert before == {p.name:p.read_bytes() for p in source.iterdir()}

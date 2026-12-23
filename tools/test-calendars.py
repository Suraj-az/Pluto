"""Calendar files and invitations in messages: times in their own zone and here, summer time, repeats, people, folded and escaped text, damage.
usage: test-calendars.py <Pluto.exe> <new work folder>"""
import argparse, base64, concurrent.futures, datetime as dt, hashlib, os, random, re, subprocess, sys, threading
from pathlib import Path

ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path)
a = ap.parse_args(); exe = a.exe.resolve(strict=True); work = a.work.resolve(); work.mkdir(parents=True)
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
lock, failed = threading.Lock(), []
UTC = dt.timezone.utc

def show(name, data, script="wait:100"):
    p = work / name; b = data if isinstance(data, bytes) else data.replace("\n", "\r\n").encode(); p.write_bytes(b)
    env = {**os.environ, "PLUTO_TEST_DUMP_INFO": "1", "PLUTO_TEST_NOLAUNCH": "1", "GLIMPSE_TEST_NOLAUNCH": "1"}
    try: r = subprocess.run([str(exe), "--snap", str(p), str(p) + ".png", "--script", script], capture_output=True, timeout=40, env=env)
    except subprocess.TimeoutExpired: return "too slow", {}, 1
    t = r.stdout.decode("utf-8", "replace").replace("\r\n", "\n")
    cells = [c.replace("↵", "\n").strip(" ") for r in re.findall(r"^doc row = (.*?) ?\|? *$", t, re.M) for c in r.split(" | ")]
    return t, cells, r.returncode or p.read_bytes() != b
def check(name, ok, *more):
    with lock:
        print("ok  " if ok else "FAIL", name, *([] if ok else [str(m)[:1800] for m in more]), flush=True)
        if not ok: failed.append(name)
def cal(*lines, head=""): return "BEGIN:VCALENDAR\nVERSION:2.0\nPRODID:-//Test//EN\n" + head + "".join("BEGIN:VEVENT\nUID:%d\n%s\nEND:VEVENT\n" % (i, l) for i, l in enumerate(lines)) + "END:VCALENDAR\n"
def row(cells, key): return next((cells[i + 1] for i in range(0, len(cells) - 1, 1) if cells[i] == key), None)

# What Windows writes for a moment here, taken from the program itself with a time that needs no conversion.
def local(y, m, d, h, mi): x = dt.datetime(y, m, d, h, mi, tzinfo=UTC).astimezone(); return x.replace(tzinfo=None)
def clock(cells, key): return re.findall(r"(\d{1,2})[:.](\d\d)(?:\s*([AaPp])\.?[Mm])?", row(cells, key) or "")
def times(cells, key): return [(int(h) % 12 + (12 if ap.lower() == "p" else 0) if ap else int(h), int(m)) for h, m, ap in clock(cells, key)]
def days(cells, key): return [int(x) for x in re.findall(r"(?<!\d)(\d{1,2})(?!\d|[:.]\d\d)", row(cells, key) or "")]

def zones():
    for zone, start, utc in (("Europe/Berlin", "20260714T100000", (2026, 7, 14, 8, 0)), ("Europe/Berlin", "20261214T100000", (2026, 12, 14, 9, 0)), ("America/New_York", "20260308T013000", (2026, 3, 8, 6, 30)), ("America/New_York", "20260308T033000", (2026, 3, 8, 7, 30)),
                             ("Pacific Standard Time", "20261224T090000", (2026, 12, 24, 17, 0)), ("Asia/Kathmandu", "20261224T090000", (2026, 12, 24, 3, 15)), ("Australia/Lord_Howe", "20260105T120000", (2026, 1, 5, 1, 0))):
        t, c, rc = show(f"z{zone.replace('/', '')}{start}.ics", cal(f"SUMMARY:Call\nDTSTART;TZID={zone}:{start}\nDURATION:PT45M"))
        w = dt.datetime.strptime(start, "%Y%m%dT%H%M%S"); here = local(*utc); e = here + dt.timedelta(minutes=45)
        same = here == w
        check(f"{zone} {start}", not rc and row(c, "Time zone") == zone and times(c, "When")[0] == (w.hour, w.minute) and (same or times(c, "In your time") == [(here.hour, here.minute), (e.hour, e.minute)]) and (same or here.day in days(c, "In your time")), c, here)
    t, c, rc = show("utc.ics", cal("SUMMARY:Call\nDTSTART:20260601T233000Z\nDTEND:20260602T003000Z")); here = local(2026, 6, 1, 23, 30)
    check("UTC over midnight", not rc and row(c, "Time zone") == "UTC" and times(c, "When") == [(23, 30), (0, 30)] and (here.hour == 23 or times(c, "In your time")[0] == (here.hour, here.minute)), c)
    t, c, rc = show("float.ics", cal("SUMMARY:Lunch\nDTSTART:20260601T120000\nDTEND:20260601T130000")); check("a time without a zone stays as it is", "None given" in (row(c, "Time zone") or "") and row(c, "In your time") is None and times(c, "When") == [(12, 0), (13, 0)], c)
    t, c, rc = show("odd.ics", cal("SUMMARY:Odd\nDTSTART;TZID=Moon/Base:20260601T120000")); check("an unknown zone says so", "Can't be told" in (row(c, "In your time") or "") and row(c, "Time zone") == "Moon/Base", c)
    own = "BEGIN:VTIMEZONE\nTZID:Our Office\nBEGIN:STANDARD\nDTSTART:16011028T030000\nRRULE:FREQ=YEARLY;BYDAY=-1SU;BYMONTH=10\nTZOFFSETFROM:+0200\nTZOFFSETTO:+0100\nEND:STANDARD\nBEGIN:DAYLIGHT\nDTSTART:16010325T020000\nRRULE:FREQ=YEARLY;BYDAY=-1SU;BYMONTH=3\nTZOFFSETFROM:+0100\nTZOFFSETTO:+0200\nEND:DAYLIGHT\nEND:VTIMEZONE\n"
    for s, utc in (("20260328T120000", (2026, 3, 28, 11, 0)), ("20260329T120000", (2026, 3, 29, 10, 0)), ("20261024T120000", (2026, 10, 24, 10, 0)), ("20261025T120000", (2026, 10, 25, 11, 0)), ("20260115T120000", (2026, 1, 15, 11, 0))):
        t, c, rc = show(f"own{s}.ics", cal(f"SUMMARY:x\nDTSTART;TZID=\"Our Office\":{s}", head=own)); here = local(*utc)
        check(f"a zone the file explains itself, {s}", (here.hour, here.minute) == (12, 0) or times(c, "In your time") == [(here.hour, here.minute)], c, here)
    t, c, rc = show("ownodd.ics", cal("SUMMARY:x\nDTSTART;TZID=Our Office:20260701T120000", head=own.replace("BYDAY=-1SU;BYMONTH=3", "BYMONTHDAY=25;BYMONTH=3"))); check("a zone with rules that aren't understood isn't guessed", "Can't be told" in (row(c, "In your time") or ""), c)
    t, c, rc = show("flight.ics", cal("SUMMARY:Flight\nDTSTART;TZID=Asia/Kolkata:20260601T100000\nDTEND;TZID=Europe/London:20260601T150000")); check("a flight: start and end in their own zones", "(Asia/Kolkata)" in (row(c, "Starts") or "") and "(Europe/London)" in (row(c, "Ends") or ""), c)

def whole_days():
    t, c, rc = show("day.ics", cal("SUMMARY:Day\nDTSTART;VALUE=DATE:20260601\nDTEND;VALUE=DATE:20260602")); check("one whole day", "all day" in row(c, "When") and "–" not in row(c, "When") and not times(c, "When"), c)
    t, c, rc = show("days.ics", cal("SUMMARY:Days\nDTSTART;VALUE=DATE:20260629\nDTEND;VALUE=DATE:20260703")); check("days from 29 June to 2 July: the end isn't part of it", 2 in days(c, "When") and 3 not in days(c, "When") and 29 in days(c, "When"), c)
    t, c, rc = show("noend.ics", cal("SUMMARY:One\nDTSTART;VALUE=DATE:20260601")); check("a day without an end", "all day" in row(c, "When"), c)

def repeats():
    for rule, words in (("FREQ=DAILY", "Every day"), ("FREQ=WEEKLY;BYDAY=MO,WE,FR;COUNT=10", "Every week on Monday, Wednesday and Friday, 10 times"), ("FREQ=WEEKLY;INTERVAL=2;BYDAY=MO,TU,WE,TH,FR;WKST=MO", "Every 2 weeks on Monday to Friday"), ("FREQ=MONTHLY;BYDAY=2TU", "Every month on the second Tuesday"),
                        ("FREQ=MONTHLY;BYDAY=-1FR", "Every month on the last Friday"), ("FREQ=MONTHLY;BYMONTHDAY=15,-1", "Every month on day 15 and the last day"), ("FREQ=YEARLY;BYMONTH=11;BYDAY=4TH", "Every year in November on the fourth Thursday"), ("FREQ=YEARLY", "Every year")):
        t, c, rc = show(re.sub(r"\W", "_", rule) + ".ics", cal(f"SUMMARY:R\nDTSTART:20260601T100000Z\nRRULE:{rule}")); check(rule, row(c, "Repeats") == words, row(c, "Repeats"))
    t, c, rc = show("until.ics", cal("SUMMARY:R\nDTSTART:20260601T100000Z\nRRULE:FREQ=DAILY;UNTIL=20260630T100000Z\nEXDATE:20260603T100000Z,20260604T100000Z")); check("until a day, without two of them", "until" in row(c, "Repeats") and "30" in row(c, "Repeats") and days(c, "Not on")[0] == 3, c)
    for rule in ("FREQ=MONTHLY;BYDAY=MO,TU,WE,TH,FR;BYSETPOS=-1", "FREQ=HOURLY", "FREQ=YEARLY;BYWEEKNO=20", "garbage"):
        t, c, rc = show("no" + re.sub(r"\W", "_", rule) + ".ics", cal(f"SUMMARY:R\nDTSTART:20260601T100000Z\nRRULE:{rule}")); check("not put in words, but shown: " + rule, "can't be put in words" in row(c, "Repeats") and rule in row(c, "Repeats"), c)

def text():
    long = "Grüße an alle Teilnehmer, " * 12
    folded = "\n ".join(("DESCRIPTION:" + long.replace(",", "\\,") + "\\nzweite Zeile\\; Ende\\\\")[i:i + 60] for i in range(0, len(long) + 60, 60))
    t, c, rc = show("text.ics", cal(f"SUMMARY;LANGUAGE=de:Tee\\, Kaffee\\; Kuchen\nLOCATION:Raum 1\\nErdgeschoss\nDTSTART:20260601T100000Z\n{folded}\nORGANIZER;CN=\"Doe, Jane: Office\":mailto:jane@example.com\nATTENDEE;CN=Al;PARTSTAT=ACCEPTED:mailto:al@example.com\nATTENDEE;ROLE=OPT-PARTICIPANT;PARTSTAT=NEEDS-ACTION;CN=\"B;C\":MAILTO:bc@example.com\nATTENDEE;CUTYPE=ROOM;PARTSTAT=DECLINED:mailto:room@example.com\nSTATUS:CANCELLED\nBEGIN:VALARM\nTRIGGER:-PT15M\nACTION:DISPLAY\nDESCRIPTION:Not this\nSUMMARY:Nor this\nEND:VALARM", head="METHOD:REQUEST\n"))
    check("folded and escaped text, names with signs", "doc heading = Tee, Kaffee; Kuchen" in t and row(c, "Where") == "Raum 1\nErdgeschoss" and row(c, "Organizer") == "Doe, Jane: Office  <jane@example.com>" and long.strip()[:200] in t and "zweite Zeile; Ende\\" in t, t[:1500])
    check("people and their answers", row(c, "Invited") == "Al  <al@example.com>  (accepted)\nB;C  <bc@example.com>  (optional, no answer yet)\nroom@example.com  (room, declined)", row(c, "Invited"))
    check("cancelled, an invitation, the reminder's words left out", row(c, "Status") == "Cancelled" and "doc status = Invitation" in t and "Not this" not in t and "Nor this" not in t, t[:900])
    t, c, rc = show("old.vcs", "BEGIN:VCALENDAR\nVERSION:1.0\nBEGIN:VEVENT\nSUMMARY;ENCODING=QUOTED-PRINTABLE;CHARSET=UTF-8:Gr=C3=BC=\n=C3=9Fe\nDTSTART:20260601T100000Z\nEND:VEVENT\nEND:VCALENDAR\n"); check("vCalendar 1.0", "doc heading = Grüße" in t, t[:900])

def many():
    ev = [f"SUMMARY:Entry {i}\nLOCATION:Place {i}\nDTSTART:{2020 + i % 5}{1 + i % 12:02}{1 + i % 28:02}T100000Z" for i in range(3000)]
    t, c, rc = show("many.ics", cal(*ev, head="X-WR-CALNAME:Work\n"), "wait:100;key:end;wait:200"); m = re.search(r"ready_ms=([\d.]+)", t)
    years = re.findall(r"^doc \w+ = (20\d\d)$", t, re.M)
    check("3000 entries as a list by year", not rc and "Work  ·  3000 entries" in t and sorted(set(years)) == years == ["2020", "2021", "2022", "2023", "2024"] and float(m[1]) < 1500, years, m and m[1], t[:600])
    t, c, rc = show("two.ics", cal("SUMMARY:A\nDTSTART:20260601T100000Z", "SUMMARY:A moved\nRECURRENCE-ID:20260608T100000Z\nDTSTART:20260609T100000Z")); check("two entries, one changes a single day", "doc heading = A moved" in t and 8 in days(c, "Changes") and "2 entries" in t, c)
    t, c, rc = show("todo.ics", "BEGIN:VCALENDAR\nBEGIN:VTODO\nSUMMARY:Pay\nDUE;VALUE=DATE:20260601\nSTATUS:NEEDS-ACTION\nEND:VTODO\nEND:VCALENDAR\n"); check("a task", "doc status = Task" in t and 1 in days(c, "Due") and row(c, "Status") == "To do", c)

def damaged():
    t, c, rc = show("baddate.ics", cal("SUMMARY:Bad\nDTSTART:20261332T990000")); check("a date that isn't one is shown as it is written", "20261332T990000" in row(c, "When") and "not a date" in row(c, "When"), c)
    t, c, rc = show("nodate.ics", cal("SUMMARY:None")); check("no date", row(c, "When") == "Not given", c)
    t, c, rc = show("cut.ics", cal("SUMMARY:Cut\nDTSTART:20260601T100000Z\nLOCATION:Here")[:-26]); check("the end is missing", "doc heading = Cut" in t and row(c, "Where") == "Here", t[:600])
    t, c, rc = show("words.ics", "just words\n"); check("not a calendar: text", "previewer=docs." in t, t[-300:])
    t, c, rc = show("none.ics", "BEGIN:VCALENDAR\nEND:VCALENDAR\n"); check("an empty calendar", "There is nothing in this calendar." in t, t[:500])
    rnd = random.Random(5); base = cal("SUMMARY:Tee\\, x\nDTSTART;TZID=Our:20260601T100000\nDTEND;TZID=Our:20260601T110000\nRRULE:FREQ=WEEKLY;BYDAY=MO;UNTIL=20270101\nATTENDEE;CN=\"A\":mailto:a@example.com\nEXDATE:20260608T100000", head="BEGIN:VTIMEZONE\nTZID:Our\nBEGIN:STANDARD\nDTSTART:19701025T030000\nRRULE:FREQ=YEARLY;BYMONTH=10;BYDAY=-1SU\nTZOFFSETFROM:+0200\nTZOFFSETTO:+0100\nEND:STANDARD\nEND:VTIMEZONE\n").encode(); bad = []
    for i in range(30):
        b = bytearray(base)
        for _ in range(rnd.randint(1, 10)):
            k = rnd.randrange(len(b)); c = rnd.random()
            if c < .5: b[k] = rnd.choice(b"0189:;=,\"\\\n -T\xff\0")
            elif c < .8: del b[k:k + rnd.randint(1, 20)]
            else: b[k:k] = b[:rnd.randint(1, 80)]
        if show(f"fuzz{i}.ics", bytes(b))[2]: bad.append(i)
    check("damaged at random", not bad, bad)

def mail():
    ics = cal("SUMMARY:Plan\nDTSTART:20260601T100000Z\nLOCATION:Room 5\nORGANIZER:mailto:x@example.com", head="METHOD:REQUEST\n"); head = "From: x@example.com\nTo: y@example.com\nSubject: Invitation: Plan\nDate: Mon, 25 May 2026 10:00:00 +0000\nMIME-Version: 1.0\n"
    t, c, rc = show("invite.eml", head + "Content-Type: multipart/mixed; boundary=m\n\n--m\nContent-Type: multipart/alternative; boundary=a\n\n--a\nContent-Type: text/plain\n\nPlease come.\n--a\nContent-Type: text/calendar; charset=utf-8; method=REQUEST\nContent-Transfer-Encoding: base64\n\n" + base64.encodebytes(ics.encode()).decode() + "--a--\n--m\nContent-Type: application/ics; name=\"invite.ics\"\nContent-Disposition: attachment; filename=\"invite.ics\"\n\n" + ics + "--m--\n")
    check("an invitation in a message: once, above the words", t.count("doc heading = Plan") == 1 and "Room 5" in c and "Please come." in t and "invite.ics" in c and "1 ATTACHMENT" in t and t.index("Room 5") < t.index("Please come."), t[:1800])
    t, c, rc = show("only.eml", head + "Content-Type: text/calendar; method=CANCEL\n\n" + ics.replace("METHOD:REQUEST", "METHOD:CANCEL")); check("a message that is only a cancellation", row(c, "Status") == "Cancelled" and "This message is empty" not in t, t[:900])
    t, c, rc = show("broken.eml", head + "Content-Type: multipart/mixed; boundary=m\n\n--m\nContent-Type: text/plain\n\nWords.\n--m\nContent-Type: text/calendar\n\nBEGIN:VCALENDAR\n--m--\n"); check("a message with a broken invitation still shows its words", "Words." in t and not rc, t[:900])

def protected():
    p = work / "safe.ics"; p.write_text(cal("SUMMARY:Call\nDTSTART;TZID=Europe/Berlin:20260714T100000"))
    r = subprocess.run([str(exe), "--isolation-test", str(p)], capture_output=True, timeout=50); check("protected viewer", r.returncode == 0, r.returncode)

with concurrent.futures.ThreadPoolExecutor(6) as ex:
    for f in [ex.submit(g) for g in (zones, whole_days, repeats, text, many, damaged, mail, protected)]:
        try: f.result()
        except Exception as e: failed.append(repr(e)); print("FAIL", repr(e), flush=True)
print(f"{len(failed)} failed" if failed else "all passed"); sys.exit(len(failed))

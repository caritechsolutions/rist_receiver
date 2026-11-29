"""
PSIP (ATSC channel map + TV guide) control for the RIST receiver GUI.

Adds /psip/* routes to rist_api.py. Each RF channel ("mux") is one psipgen process:
  /etc/psipgen/<name>.json   what the GUI saved
  /etc/psipgen/<name>.conf   generated from it, read by psipgen (re-read live)
  psipgen@<name>.service     the running generator
Guide data comes from CARI-IPTV through psip-epg-fetch (settings in /etc/psipgen/fetch.ini).
"""
import glob
import json
import os
import re
import secrets
import shutil
import subprocess
import time
import urllib.error
import urllib.request

from fastapi import APIRouter, Body, HTTPException

router = APIRouter(prefix="/psip")
public_router = APIRouter(prefix="/public")     # no login: only what a lobby screen may show

CONF_DIR = os.environ.get("PSIP_CONF_DIR", "/etc/psipgen")
STATE_DIR = os.environ.get("PSIP_STATE_DIR", "/var/lib/psipgen")
RUN_DIR = os.environ.get("PSIP_RUN_DIR", "/run/psipgen")
PSIPGEN = os.environ.get("PSIPGEN_BIN", "/usr/local/bin/psipgen")
FETCHER = os.environ.get("PSIP_FETCH_BIN", "/usr/local/bin/psip-epg-fetch")
RECEIVER_CONFIG = os.environ.get("RIST_RECEIVER_CONFIG", "receiver_config.yaml")
INSTALL_CMD = ('curl -sSL "https://raw.githubusercontent.com/caritechsolutions/rist_receiver/main/'
               'psip/install.sh?$(date +%s)" | sudo bash')

NAME_RE = re.compile(r"^[a-z0-9][a-z0-9_-]{0,31}$")
UDP_RE = re.compile(r"^udp://@?(\d{1,3}(?:\.\d{1,3}){3}):(\d{1,5})$")
IP_RE = re.compile(r"^\d{1,3}(?:\.\d{1,3}){3}$")
KEY_RE = re.compile(r"^[a-z0-9]{6,16}$")
GUIDE_VERSION = 2       # psipgen version that understands guide / overrides / key in its config
_version_cache = {}


def _generator_version():
    """0 = not installed, 1 = first release (no -V), 2+ = what `psipgen -V` reports."""
    if not _installed():
        return 0
    try:
        stamp = os.stat(PSIPGEN).st_mtime_ns
    except OSError:
        return 0
    if _version_cache.get("stamp") == stamp:          # asked on every status poll, so ask the binary once
        return _version_cache["version"]
    try:
        r = subprocess.run([PSIPGEN, "-V"], capture_output=True, text=True, timeout=5)
        m = re.match(r"psipgen (\d+)", r.stdout or "")
        version = int(m.group(1)) if m else 1
    except (OSError, subprocess.TimeoutExpired):
        version = 1
    _version_cache.update(stamp=stamp, version=version)
    return version


def _installed():
    return os.path.isfile(PSIPGEN) and os.access(PSIPGEN, os.X_OK)


def _clean(text, limit):
    """One line, no characters that could break the config file."""
    return re.sub(r"\s+", " ", re.sub(r"[\x00-\x1f#]+", " ", str(text or ""))).strip()[:limit]


def _int(value, lo, hi, what):
    try:
        n = int(str(value), 0) if isinstance(value, str) else int(value)
    except (TypeError, ValueError):
        raise HTTPException(status_code=400, detail=f"{what} must be a number")
    if n < lo or n > hi:
        raise HTTPException(status_code=400, detail=f"{what} must be between {lo} and {hi}")
    return n


def _check_name(name):
    if not NAME_RE.match(name or "") or name in ("example", "fetch"):
        raise HTTPException(status_code=400, detail="RF name: lowercase letters, digits, - and _ only (32 max)")
    return name


def _paths(name):
    return (os.path.join(CONF_DIR, name + ".json"), os.path.join(CONF_DIR, name + ".conf"))


def _validate(name, body):
    """Turn what the page sent into a clean mux record, or raise 400 with a plain reason."""
    mode = body.get("mode", "tvct")
    if mode not in ("tvct", "cvct"):
        raise HTTPException(status_code=400, detail="Mode must be tvct (antenna) or cvct (cable)")
    output = str(body.get("output", "")).strip()
    m = UDP_RE.match(output)
    if not m or not 1 <= int(m.group(2)) <= 65535 or any(int(o) > 255 for o in m.group(1).split(".")):
        raise HTTPException(status_code=400, detail="Output must look like udp://239.10.10.1:5000")
    interface = str(body.get("interface", "")).strip()
    if interface and not IP_RE.match(interface):
        raise HTTPException(status_code=400, detail="Output interface must be a local IP address, or left empty")
    modulation = body.get("modulation") or ("qam256" if mode == "cvct" else "8vsb")
    if modulation not in ("8vsb", "qam64", "qam256"):
        raise HTTPException(status_code=400, detail="Modulation must be 8vsb, qam64 or qam256")
    mux = {
        "name": name,
        "mode": mode,
        "modulation": modulation,
        "tsid": _int(body.get("tsid", 1), 1, 65535, "Transport stream ID"),
        "output": "udp://%s:%s" % (m.group(1), m.group(2)),
        "interface": interface,
        "guide_hours": _int(body.get("guide_hours", 24), 12, 96, "Guide hours"),
        "descriptions": bool(body.get("descriptions", True)),
        "filler": bool(body.get("filler", True)),
        "max_bitrate": _int(body.get("max_bitrate", 1000), 64, 20000, "Maximum bit rate"),
        "channels": [],
    }
    mux["guide_hours"] -= mux["guide_hours"] % 3
    chans = body.get("channels") or []
    if not isinstance(chans, list) or not chans:
        raise HTTPException(status_code=400, detail="Add at least one channel")
    if len(chans) > 64:
        raise HTTPException(status_code=400, detail="64 channels maximum per RF")
    seen_num, seen_prog, seen_key = set(), set(), set()
    for i, c in enumerate(chans):
        label = _clean(c.get("name"), 100) or "channel %d" % (i + 1)
        ch = {
            "name": _clean(c.get("name"), 100),
            "short_name": _clean(c.get("short_name"), 7),
            "major": _int(c.get("major"), 1, 999, f"{label}: major number"),
            "minor": _int(c.get("minor", 1), 0, 999, f"{label}: minor number"),
            "program": _int(c.get("program"), 1, 65535, f"{label}: program number"),
            "pcr_pid": _int(c.get("pcr_pid") or 0, 0, 8190, f"{label}: PCR PID"),
            "epg_id": _clean(c.get("epg_id"), 32),
            "source": _clean(c.get("source"), 64),
            "key": str(c.get("key") or ""),
            "es": [],
        }
        # the key ties local guide edits to this channel; it survives renames and renumbering
        if not KEY_RE.match(ch["key"]) or ch["key"] in seen_key:
            ch["key"] = secrets.token_hex(4)
        seen_key.add(ch["key"])
        if not ch["name"]:
            raise HTTPException(status_code=400, detail=f"Channel {i + 1} needs a name")
        if ch["epg_id"] and not ch["epg_id"].isdigit():
            raise HTTPException(status_code=400, detail=f"{label}: guide channel must be a CARI-IPTV channel ID")
        if (ch["major"], ch["minor"]) in seen_num:
            raise HTTPException(status_code=400, detail=f"Channel number {ch['major']}.{ch['minor']} is used twice")
        if ch["program"] in seen_prog:
            raise HTTPException(status_code=400, detail=f"Program number {ch['program']} is used twice")
        seen_num.add((ch["major"], ch["minor"]))
        seen_prog.add(ch["program"])
        for e in (c.get("es") or [])[:8]:
            lang = re.sub(r"[^a-z]", "", str(e.get("lang", "")).lower())[:3]
            ch["es"].append({
                "type": _int(e.get("type"), 1, 255, f"{label}: stream type"),
                "pid": _int(e.get("pid"), 16, 8190, f"{label}: stream PID"),
                "lang": lang if len(lang) == 3 else "",
            })
        mux["channels"].append(ch)
    return mux


def _conf_text(mux):
    n = mux["name"]
    out = [
        "# Generated by the RIST receiver GUI - edit on the PSIP page, not here.",
        "mode = %s" % mux["mode"],
        "modulation = %s" % mux["modulation"],
        "tsid = %d" % mux["tsid"],
        "output = %s" % mux["output"],
    ]
    if mux["interface"]:
        out.append("interface = %s" % mux["interface"])
    out += [
        "schedule = %s" % os.path.join(STATE_DIR, n + ".tsv"),
        "state = %s" % os.path.join(STATE_DIR, n + ".state"),
        "status = %s" % os.path.join(RUN_DIR, n + ".json"),
    ]
    guide_ok = _generator_version() >= GUIDE_VERSION      # an older binary would reject these keys
    if guide_ok:
        out += [
            "guide = %s" % _guide_path(n),
            "overrides = %s" % _overrides_path(n),
        ]
    out += [
        "eit_count = %d" % (mux["guide_hours"] // 3),
        "ett = %d" % (1 if mux["descriptions"] else 0),
        "filler = %d" % (1 if mux["filler"] else 0),
        "max_bitrate = %d" % mux["max_bitrate"],
    ]
    for c in mux["channels"]:
        out += ["", "[channel]", "name = %s" % c["name"]]
        if guide_ok and c.get("key"):
            out.append("key = %s" % c["key"])
        if c["short_name"]:
            out.append("short_name = %s" % c["short_name"])
        out += ["major = %d" % c["major"], "minor = %d" % c["minor"], "program = %d" % c["program"]]
        if c["pcr_pid"]:
            out.append("pcr_pid = %d" % c["pcr_pid"])
        for e in c["es"]:
            out.append("es = %d,%d%s" % (e["type"], e["pid"], "," + e["lang"] if e["lang"] else ""))
        if c["epg_id"]:
            out.append("epg_id = %s" % c["epg_id"])
    return "\n".join(out) + "\n"


def _guide_path(name):
    return os.path.join(RUN_DIR, name + ".guide.json")


def _overrides_path(name):
    return os.path.join(STATE_DIR, name + ".overrides.tsv")


def _upgrade(name, mux):
    """RFs saved before the guide grid existed get channel keys and the new config lines."""
    if _generator_version() < GUIDE_VERSION:
        return mux
    changed = False
    seen = set()
    for c in mux.get("channels", []):
        if not KEY_RE.match(str(c.get("key") or "")) or c["key"] in seen:
            c["key"] = secrets.token_hex(4)
            changed = True
        seen.add(c["key"])
    json_path, conf_path = _paths(name)
    try:
        with open(conf_path, encoding="utf-8") as f:
            has_guide = "\nguide = " in f.read()
    except OSError:
        has_guide = False
    if changed or not has_guide:
        _write(json_path, json.dumps(mux, indent=2) + "\n")
        _write(conf_path, _conf_text(mux))
    return mux


def _write(path, text, mode=0o644):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        f.write(text)
    os.chmod(tmp, mode)
    os.replace(tmp, path)


def _load(name):
    try:
        with open(_paths(name)[0], encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def _systemctl(*args):
    try:
        r = subprocess.run(["systemctl", *args], capture_output=True, text=True, timeout=20)
        return r.returncode, (r.stdout + r.stderr).strip()
    except (OSError, subprocess.TimeoutExpired) as e:
        return 1, str(e)


def _service_state(name):
    """running / stopped / failed"""
    _, out = _systemctl("is-active", "psipgen@%s.service" % name)
    state = out.splitlines()[0].strip() if out else "inactive"
    if state in ("active", "activating", "reloading"):
        return "running"
    return "failed" if state == "failed" else "stopped"


def _pids(mux):
    n = mux["guide_hours"] // 3
    pids = [0x1FFB] + [0x1D00 + k for k in range(n)]
    if mux["descriptions"]:
        pids += [0x1E00 + k for k in range(n)]
    return pids


def _read_ini():
    settings = {}
    try:
        with open(os.path.join(CONF_DIR, "fetch.ini"), encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line and line[0] not in "#;" and "=" in line:
                    k, v = line.split("=", 1)
                    settings[k.strip()] = re.split(r"\s#", v, maxsplit=1)[0].strip()
    except OSError:
        pass
    return settings


def _key_set(settings):
    key = settings.get("key", "")
    return bool(key) and not key.startswith("site_PASTE")


def _receiver_channels():
    try:
        import yaml
        with open(RECEIVER_CONFIG, encoding="utf-8") as f:
            cfg = yaml.safe_load(f) or {}
    except Exception:
        return []
    out = []
    for cid, c in (cfg.get("channels") or {}).items():
        url = str(c.get("output", ""))
        if UDP_RE.match(url):
            out.append({"id": cid, "name": c.get("name") or cid, "output": url})
    return sorted(out, key=lambda c: str(c["name"]).lower())


@router.get("/status")
def psip_status():
    muxes = []
    for path in sorted(glob.glob(os.path.join(CONF_DIR, "*.json"))):
        name = os.path.basename(path)[:-5]
        mux = _load(name)
        if not mux or not NAME_RE.match(name):
            continue
        mux = _upgrade(name, mux)
        live = None
        try:
            with open(os.path.join(RUN_DIR, name + ".json"), encoding="utf-8") as f:
                live = json.load(f)
        except (OSError, ValueError):
            pass
        state = _service_state(name)
        muxes.append({
            "name": name, "mode": mux["mode"], "tsid": mux["tsid"], "output": mux["output"],
            "channels": len(mux["channels"]), "guide_hours": mux["guide_hours"],
            "state": state, "live": live if state == "running" else None, "pids": _pids(mux),
        })
    settings = _read_ini()
    version = _generator_version()
    return {
        "installed": version > 0,
        "guide_grid": version >= GUIDE_VERSION,
        "install_command": INSTALL_CMD,
        "muxes": muxes,
        "guide_source": {"url": settings.get("url", ""), "key_set": _key_set(settings)},
        "receiver_channels": _receiver_channels(),
    }


@router.get("/muxes/{name}")
def psip_get_mux(name: str):
    mux = _load(_check_name(name))
    if not mux:
        raise HTTPException(status_code=404, detail="No such RF")
    return mux


@router.put("/muxes/{name}")
def psip_save_mux(name: str, body: dict = Body(...)):
    _check_name(name)
    mux = _validate(name, body)
    for other in glob.glob(os.path.join(CONF_DIR, "*.json")):
        oname = os.path.basename(other)[:-5]
        o = _load(oname)
        if o and oname != name and o.get("output") == mux["output"]:
            raise HTTPException(status_code=400, detail=f"Output {mux['output']} is already used by RF '{oname}'")
    json_path, conf_path = _paths(name)
    os.makedirs(STATE_DIR, exist_ok=True)
    _write(json_path, json.dumps(mux, indent=2) + "\n")
    _write(conf_path, _conf_text(mux))      # psipgen re-reads this within a couple of seconds
    return {"status": "saved", "mux": mux, "pids": _pids(mux)}


@router.delete("/muxes/{name}")
def psip_delete_mux(name: str):
    _check_name(name)
    if not _load(name):
        raise HTTPException(status_code=404, detail="No such RF")
    _systemctl("disable", "--now", "psipgen@%s.service" % name)
    for path in list(_paths(name)) + [os.path.join(STATE_DIR, name + ext) for ext in (".tsv", ".state", ".overrides.tsv")]:
        try:
            os.remove(path)
        except OSError:
            pass
    return {"status": "deleted"}


@router.post("/muxes/{name}/start")
def psip_start(name: str):
    _check_name(name)
    if not _load(name):
        raise HTTPException(status_code=404, detail="No such RF")
    if not _installed():
        raise HTTPException(status_code=400, detail="psipgen is not installed on this box")
    code, out = _systemctl("enable", "--now", "psipgen@%s.service" % name)
    if code != 0:
        raise HTTPException(status_code=500, detail="Could not start: " + out[-300:])
    if _key_set(_read_ini()) and os.path.isfile(FETCHER):
        subprocess.Popen([FETCHER], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)   # fill the guide now
    return {"status": "started", "state": _service_state(name)}


@router.post("/muxes/{name}/stop")
def psip_stop(name: str):
    _check_name(name)
    code, out = _systemctl("disable", "--now", "psipgen@%s.service" % name)
    if code != 0:
        raise HTTPException(status_code=500, detail="Could not stop: " + out[-300:])
    return {"status": "stopped"}


def _read_guide(name):
    _check_name(name)
    if not _load(name):
        raise HTTPException(status_code=404, detail="No such RF")
    if _generator_version() < GUIDE_VERSION:
        raise HTTPException(status_code=409, detail="The generator on this box is too old for the guide grid. Run the PSIP install command again.")
    if _service_state(name) != "running":
        raise HTTPException(status_code=409, detail="Start this RF to see the guide it sends")
    try:
        with open(_guide_path(name), encoding="utf-8", errors="replace") as f:
            return json.load(f)
    except (OSError, ValueError):
        raise HTTPException(status_code=409, detail="The guide is not ready yet. Try again in a few seconds.")


def _read_overrides(name):
    rows = []
    try:
        with open(_overrides_path(name), encoding="utf-8", errors="replace") as f:
            for line in f:
                p = line.rstrip("\n").split("\t")
                if len(p) >= 5 and p[1].lstrip("-").isdigit():
                    rows.append(p[:5])
    except OSError:
        pass
    return rows


def _write_overrides(name, rows):
    cutoff = int(time.time()) - 2 * 86400            # edits to programmes long past are dropped
    rows = [r for r in rows if int(r[1]) >= cutoff]
    os.makedirs(STATE_DIR, exist_ok=True)
    _write(_overrides_path(name), "".join("\t".join(r) + "\n" for r in rows))


def _line(text, limit):
    return re.sub(r"\s+", " ", str(text or "")).strip()[:limit]


@router.get("/muxes/{name}/guide")
def psip_guide(name: str):
    """The guide exactly as this RF is sending it (written by psipgen on every rebuild)."""
    return _read_guide(name)


@router.put("/muxes/{name}/guide/edit")
def psip_guide_edit(name: str, body: dict = Body(...)):
    """Replace one programme's title and description on this box only."""
    guide = _read_guide(name)
    key = str(body.get("key", ""))
    start = _int(body.get("start"), 0, 2 ** 40, "Start time")
    title = _line(body.get("title"), 120)
    desc = _line(body.get("description"), 1000)
    if not title:
        raise HTTPException(status_code=400, detail="The title cannot be empty")
    event = None
    for ch in guide.get("channels", []):
        if ch.get("key") == key:
            event = next((e for e in ch.get("events", []) if int(e.get("start", -1)) == start), None)
    if not KEY_RE.match(key) or event is None:
        raise HTTPException(status_code=404, detail="That programme is no longer in the guide. Reload and try again.")
    rows = [r for r in _read_overrides(name) if not (r[0] == key and int(r[1]) == start)]
    rows.append([key, str(start), str(event.get("feed_title", "")), title, desc])
    _write_overrides(name, rows)
    return {"status": "saved"}


@router.post("/muxes/{name}/guide/revert")
def psip_guide_revert(name: str, body: dict = Body(...)):
    """Drop a local edit so the programme shows what the feed says again."""
    _check_name(name)
    key = str(body.get("key", ""))
    start = _int(body.get("start"), 0, 2 ** 40, "Start time")
    rows = _read_overrides(name)
    kept = [r for r in rows if not (r[0] == key and int(r[1]) == start)]
    if len(kept) == len(rows):
        raise HTTPException(status_code=404, detail="There is no edit on that programme")
    _write_overrides(name, kept)
    return {"status": "reverted"}


@router.post("/probe")
def psip_probe(body: dict = Body(...)):
    """Read PAT/PMT from a UDP stream so the page can fill in program number and PIDs."""
    url = str(body.get("url", "")).strip()
    if not UDP_RE.match(url):
        raise HTTPException(status_code=400, detail="Stream address must look like udp://224.2.2.2:10000")
    if not _installed():
        raise HTTPException(status_code=400, detail="psipgen is not installed on this box")
    cmd = [PSIPGEN, "-p", url.replace("udp://@", "udp://"), "-w", "5"]
    iface = str(body.get("interface", "")).strip()
    if iface and IP_RE.match(iface):
        cmd += ["-i", iface]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
        data = json.loads(r.stdout)
    except (OSError, subprocess.TimeoutExpired, ValueError):
        raise HTTPException(status_code=500, detail="Probe failed to run")
    if data.get("packets", 0) == 0:
        raise HTTPException(status_code=404, detail="Nothing is arriving on %s. Is the channel running?" % url)
    if not data.get("programs"):
        raise HTTPException(status_code=404, detail="A stream is arriving on %s but no program table was found in it" % url)
    return data


@router.get("/guide-source")
def psip_get_source():
    s = _read_ini()
    return {"url": s.get("url", ""), "key_set": _key_set(s), "hours": int(s.get("hours", "30") or 30)}


@router.put("/guide-source")
def psip_set_source(body: dict = Body(...)):
    old = _read_ini()
    url = str(body.get("url", "")).strip().rstrip("/")
    if not re.match(r"^https?://[A-Za-z0-9._:\-\[\]]+(/[A-Za-z0-9._~/\-]*)?$", url):
        raise HTTPException(status_code=400, detail="Server address must look like https://player.caritech.net/api/v1/site")
    key = str(body.get("key", "")).strip() or old.get("key", "")
    if not re.match(r"^[A-Za-z0-9_\-]{16,128}$", key):
        raise HTTPException(status_code=400, detail="Paste the site key from the CARI-IPTV Site Keys page")
    text = "# Written by the RIST receiver GUI (PSIP page).\nurl = %s\nkey = %s\nhours = %s\n" % (
        url, key, old.get("hours", "30") or "30")
    _write(os.path.join(CONF_DIR, "fetch.ini"), text, 0o600)
    return {"status": "saved", "url": url, "key_set": True}


def _api(path):
    s = _read_ini()
    if not s.get("url") or not _key_set(s):
        raise HTTPException(status_code=400, detail="Set the guide server address and site key first")
    req = urllib.request.Request(s["url"].rstrip("/") + path, headers={
        "X-Site-Key": s["key"], "Accept": "application/json", "User-Agent": "rist-receiver-psip/1"})
    try:
        with urllib.request.urlopen(req, timeout=15) as r:
            return json.loads(r.read().decode("utf-8"))
    except urllib.error.HTTPError as e:
        if e.code == 401:
            raise HTTPException(status_code=502, detail="The guide server rejected the site key")
        raise HTTPException(status_code=502, detail="Guide server answered with error %d" % e.code)
    except (urllib.error.URLError, OSError, ValueError) as e:
        raise HTTPException(status_code=502, detail="Could not reach the guide server: %s" % getattr(e, "reason", e))


@router.get("/guide-channels")
def psip_guide_channels():
    """Channel list from CARI-IPTV, for the guide dropdown."""
    data = _api("/channels").get("data") or []
    return [{"id": int(c["id"]), "name": str(c.get("name", "")),
             "upcoming_programmes": int(c.get("upcoming_programmes") or 0)} for c in data if "id" in c]


@router.post("/fetch-now")
def psip_fetch_now():
    if not os.path.isfile(FETCHER):
        raise HTTPException(status_code=400, detail="psip-epg-fetch is not installed on this box")
    try:
        r = subprocess.run([FETCHER], capture_output=True, text=True, timeout=120)
    except (OSError, subprocess.TimeoutExpired) as e:
        raise HTTPException(status_code=500, detail="Fetch did not finish: %s" % e)
    return {"ok": r.returncode == 0, "log": (r.stderr or r.stdout).strip()[-2000:]}


_public_cache = {}


@public_router.get("/guide")
def public_guide(rf: str = "", hours: int = 2):
    """Open, read-only TV guide for signage screens: channel numbers, names and programmes only.

    Covers every running RF (or just ?rf=name), from half an hour back to a few hours ahead.
    """
    hours = max(1, min(int(hours), 6))
    rf = rf if NAME_RE.match(rf or "") else ""
    now = int(time.time())
    cached = _public_cache.get((rf, hours))
    if cached and now - cached[0] < 10:              # an open route must stay cheap however often it is polled
        return cached[1]
    lo, hi = now - 1800, now + hours * 3600 + 1800
    channels = []
    if _generator_version() >= GUIDE_VERSION:
        for path in sorted(glob.glob(os.path.join(CONF_DIR, "*.json"))):
            name = os.path.basename(path)[:-5]
            if not NAME_RE.match(name) or (rf and name != rf) or _service_state(name) != "running":
                continue
            try:
                with open(_guide_path(name), encoding="utf-8", errors="replace") as f:
                    guide = json.load(f)
            except (OSError, ValueError):
                continue
            for ch in guide.get("channels", []):
                events = [{"start": int(e["start"]), "dur": int(e["dur"]), "title": str(e.get("title", "")),
                           "desc": str(e.get("desc", ""))}
                          for e in ch.get("events", []) if int(e["start"]) < hi and int(e["start"]) + int(e["dur"]) > lo]
                channels.append({"major": int(ch.get("major", 0)), "minor": int(ch.get("minor", 0)),
                                 "name": str(ch.get("name", "")), "events": events})
    channels.sort(key=lambda c: (c["major"], c["minor"]))
    result = {"now": now, "channels": channels}
    _public_cache[(rf, hours)] = (now, result)
    return result

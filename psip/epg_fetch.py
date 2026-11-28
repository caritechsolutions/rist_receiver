#!/usr/bin/env python3
"""
psip-epg-fetch - pull guide data from CARI-IPTV into psipgen schedule files.

Reads /etc/psipgen/fetch.ini (API address and site key), then for every
/etc/psipgen/<name>.conf asks the API for the channels named by its numeric
epg_id lines and rewrites that config's schedule file. psipgen notices the new
file by itself.

If the API cannot be reached nothing is touched, so the guide carries on from
the last good copy. Standard library only.
"""
import glob
import json
import os
import re
import sys
import time
import urllib.error
import urllib.request

CONF_DIR = os.environ.get("PSIP_CONF_DIR", "/etc/psipgen")


def log(msg):
    print(msg, file=sys.stderr, flush=True)


def read_kv(path):
    """key = value lines; returns (settings before the first [channel], list of epg_ids)."""
    top, ids, in_channel = {}, [], False
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line or line[0] in "#;":
                continue
            if line.lower() == "[channel]":
                in_channel = True
                continue
            if "=" not in line:
                continue
            k, v = line.split("=", 1)
            v = re.split(r"\s#", v, maxsplit=1)[0].strip()
            k = k.strip()
            if in_channel:
                if k == "epg_id" and v:
                    ids.append(v)
            else:
                top[k] = v
    return top, ids


def clean(text):
    return re.sub(r"\s+", " ", text or "").strip()


def load_cache(path):
    """Existing schedule lines grouped by epg_id."""
    cache = {}
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                parts = line.rstrip("\n").split("\t")
                if len(parts) >= 4 and parts[1].isdigit() and parts[2].isdigit():
                    cache.setdefault(parts[0], []).append(line.rstrip("\n"))
    except OSError:
        pass
    return cache


def fetch(base, key, ids, hours, timeout):
    url = "%s/epg?channels=%s&hours=%d" % (base.rstrip("/"), ",".join(ids), hours)
    req = urllib.request.Request(url, headers={"X-Site-Key": key, "Accept": "application/json",
                                               "User-Agent": "psip-epg-fetch/1"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        body = json.loads(r.read().decode("utf-8"))
    if not isinstance(body, dict) or not isinstance(body.get("data"), list):
        raise ValueError("unexpected reply from the EPG API")
    return body["data"]


def main():
    ini = os.path.join(CONF_DIR, "fetch.ini")
    try:
        settings, _ = read_kv(ini)
    except OSError as e:
        log("cannot read %s: %s" % (ini, e))
        return 2
    base, key = settings.get("url", ""), settings.get("key", "")
    if not base or not key or key.startswith("site_PASTE"):
        log("%s needs url and key" % ini)
        return 2
    hours = int(settings.get("hours", "30") or 30)
    timeout = int(settings.get("timeout", "20") or 20)

    failed = 0
    for conf in sorted(glob.glob(os.path.join(CONF_DIR, "*.conf"))):
        name = os.path.basename(conf)[:-5]
        try:
            top, ids = read_kv(conf)
        except OSError as e:
            log("%s: %s" % (name, e))
            failed += 1
            continue
        sched = top.get("schedule", "")
        try:                                     # cover everything this RF's guide shows
            want = max(hours, int(top.get("eit_count", "8"), 0) * 3 + 3)
        except ValueError:
            want = hours
        ids = sorted({i for i in ids if i.isdigit()}, key=int)
        if not sched or not ids:
            continue
        try:
            rows = fetch(base, key, ids, min(want, 100), timeout)
        except (urllib.error.URLError, OSError, ValueError) as e:
            log("%s: fetch failed (%s); keeping the existing guide" % (name, e))
            failed += 1
            continue

        fresh = {}
        for r in rows:
            try:
                cid, start, dur = str(int(r["channel_id"])), int(r["start"]), int(r["duration"])
            except (KeyError, TypeError, ValueError):
                continue
            title = clean(r.get("title")) or "Programme"
            if dur <= 0:
                continue
            fresh.setdefault(cid, []).append("%s\t%d\t%d\t%s\t%s" % (cid, start, dur, title, clean(r.get("description"))))

        # A channel the API returned nothing for keeps whatever future programmes we already had
        cache = load_cache(sched)
        now = int(time.time())
        lines, kept = [], 0
        for cid in ids:
            if cid in fresh:
                lines += fresh[cid]
            else:
                old = [l for l in cache.get(cid, []) if int(l.split("\t")[1]) + int(l.split("\t")[2]) > now - 10800]
                kept += len(old)
                lines += old
        text = "".join(l + "\n" for l in lines)

        try:
            with open(sched, encoding="utf-8") as f:
                unchanged = f.read() == text
        except OSError:
            unchanged = False
        if unchanged:
            log("%s: guide unchanged (%d programmes)" % (name, len(lines)))
            continue
        os.makedirs(os.path.dirname(sched) or ".", exist_ok=True)
        tmp = sched + ".new"
        with open(tmp, "w", encoding="utf-8") as f:
            f.write(text)
        os.replace(tmp, sched)
        log("%s: wrote %d programmes for %d of %d channels%s" % (
            name, len(lines), len(fresh), len(ids), " (%d kept from the last copy)" % kept if kept else ""))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())

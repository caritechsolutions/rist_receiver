# psipgen - ATSC PSIP generator

Builds the ATSC 1.0 tables a TV needs for channel names, numbers, clock and guide,
and sends them as a PSIP-only transport stream over UDP:

| Table | PID | Purpose |
|---|---|---|
| MGT, TVCT or CVCT, STT | 0x1FFB | table index, channel map, clock |
| EIT-0 ... EIT-n | 0x1D00 + n | guide, 3 hours per table |
| ETT-0 ... ETT-n | 0x1E00 + n | programme descriptions |

On the modulator: turn its own VCT off, add this stream as a UDP input, and pass
through PID 0x1FFB plus the EIT and ETT PIDs. One psipgen process serves one RF channel.

## Install

    curl -sSL "https://raw.githubusercontent.com/caritechsolutions/rist_receiver/main/psip/install.sh?$(date +%s)" | sudo bash

Then copy `/etc/psipgen/example.conf.sample` to `/etc/psipgen/<name>.conf`, edit it and run
`systemctl enable --now psipgen@<name>`.

## Behaviour

- **Clock**: the STT is rebuilt from the system clock every second, so keep NTP running.
- **Guide roll**: every 3 hours (00:00, 03:00 ... UTC) the EITs shift down one slot on their own.
- **Versions**: each table's version number goes up by one whenever its content changes
  (config edit, guide update, 3-hour roll) and the MGT follows. Versions are kept in the
  `state` file so a restart with unchanged content keeps the same numbers.
- **Live changes**: the config and schedule files are re-read within about 2 seconds of being
  saved. A config with errors is rejected and the running one is kept.
- **Bit rate**: output is constant bit rate, sized automatically (about 120 kb/s for a few
  channels, about 700 kb/s for 40 channels with descriptions) and capped by `max_bitrate`.
  If the cap is too low the far-ahead guide tables repeat more slowly; nothing is dropped.

## Schedule file

Tab-separated, UTF-8, one programme per line:

    epg_id <TAB> start (Unix seconds, UTC) <TAB> duration (seconds) <TAB> title <TAB> description

`epg_id` ties a line to the channel with the same `epg_id` in the config. Lines for unknown
ids are ignored. Gaps, and channels with no lines at all, are filled with hourly
"<channel name> Programming" blocks (set `filler_title` per channel to change the text,
or `filler = 0` to switch this off).

## Guide data from CARI-IPTV

`psip-epg-fetch` runs every 15 minutes (systemd timer). It reads `/etc/psipgen/fetch.ini`
(server address and site key) and, for each `/etc/psipgen/<name>.conf`, fetches the channels
named by the numeric `epg_id` lines and rewrites that config's schedule file.

- Set each channel's `epg_id` to its CARI-IPTV channel ID.
- Create the site key on the CARI-IPTV server: `php scripts/site-key.php add "Site name"`.
- If the server cannot be reached, or returns nothing for a channel, the last good guide is kept.
- Run it by hand with `sudo psip-epg-fetch`; check it with `journalctl -u psip-epg-fetch`.

## GUI

The RIST receiver GUI has a **TV Guide** page (`psip.html`, linked from the dashboard). It sets the
guide source, probes the receiver's channels for program numbers and PIDs, lets you set channel
numbers and pick each channel's guide, and starts or stops each RF. What it saves goes to
`/etc/psipgen/<name>.json`, and the `.conf` file is generated from that, so edit on the page.

Each running RF has a **Guide** button showing the grid exactly as it is being sent (psipgen writes
it to `/run/psipgen/<name>.guide.json` on every rebuild). Clicking a programme lets you change its
title and description for this box only. Edits are kept in `/var/lib/psipgen/<name>.overrides.tsv`,
reach the TVs within a few seconds, and drop away if the feed later replaces that programme.

**Open guide for signage:** `http://<box>/guide.html` needs no login and shows only the guide: every
running RF, the next 2 hours, paging every 10 seconds when the channels do not fit one screen. Options
go in the address: `tz=America/Barbados`, `title=...`, `hours=1..4`, `seconds=...`, `rows=...`,
`rf=<name>`, `clock=24`. Its data comes from the one open API route, `/public/guide`.

`psipgen -p udp://address:port` is the probe the page uses; it prints the stream's programs and PIDs as JSON.

## Not included yet

Ratings (RRT / content advisory), caption service descriptors and daylight-saving flags.

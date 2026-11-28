/*
 * psipgen - ATSC A/65 PSIP generator (MGT, TVCT/CVCT, STT, EIT, ETT)
 *
 * Emits a PSIP-only MPEG transport stream over UDP at a constant bit rate.
 * A modulator passes the PSIP PIDs through into its own mux:
 *   base PID 0x1FFB (MGT, VCT, STT) plus the EIT and ETT PIDs set in the config.
 *
 * One process serves one RF channel (one transport stream).
 * No external libraries.
 *
 * Usage: psipgen -c /etc/psipgen/<name>.conf [-t seconds_time_shift]
 *        psipgen -p udp://address:port [-w seconds] [-i local_ip]
 *            probe a transport stream and print its programs and PIDs as JSON
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Bumped when the config gains keys an older binary would reject (2: guide, overrides, key) */
#define PSIPGEN_VERSION 2

#define GPS_EPOCH   315964800LL /* 1980-01-06 00:00:00 UTC as Unix time */
#define WINDOW      10800       /* each EIT covers 3 hours */
#define PSIP_PID    0x1FFB
#define MAX_CH      64
#define MAX_ES      8
#define MAX_EIT     32
#define SEC_MAX     1024        /* MGT / VCT section limit */
#define SEC_MAX_BIG 4096        /* EIT / ETT section limit */
#define QMAX        32768       /* output queue, TS packets */

typedef struct { int type, pid; char lang[4]; } es_t;

typedef struct {
    char name[128], short_name[32], epg_id[64], filler_title[128], key[24];
    int major, minor, program, source_id, pcr_pid, hidden, service_type, nes;
    es_t es[MAX_ES];
} chan_t;

typedef struct {
    int cable, tsid, modulation, eit_count, eit_pid_base, ett_pid_base;
    int gps_utc_offset, bitrate, max_bitrate, ttl, ett_enable, filler;
    int iv_mgt, iv_vct, iv_stt, iv_eit0, iv_eit1, iv_eitn, iv_ett0, iv_ettn;
    char output[128], iface[64], schedule[256], state[256], status[256], guide[256], overrides[256];
    chan_t ch[MAX_CH];
    int nch;
} cfg_t;

/* orig = the feed's title when a local edit replaced it (NULL otherwise) */
typedef struct { int ch, id, dur, filler; int64_t start; char *title, *desc, *orig; } ev_t;

typedef struct { uint8_t *d; int len; } sec_t;

typedef struct {
    char name[16];
    int pid, interval, version, have, nsec, cap, bytes, pkts;
    uint32_t hash;
    sec_t *sec;
    int64_t due, late_due;
} slot_t;

enum { S_MGT, S_VCT, S_EIT, S_ETT = S_EIT + MAX_EIT, S_COUNT = S_ETT + MAX_EIT };

static cfg_t cfg;
static slot_t slot[S_COUNT];
static ev_t *ev;
static int nev, evcap;
/* two queues: hi = base PID + EIT-0 (tight repetition), lo = everything else.
 * A PID only ever lives in one queue, so its sections stay in order. */
typedef struct { uint8_t pkt[QMAX][188]; int head, len; } queue_t;
static queue_t q_hi, q_lo;
static uint8_t cc[8192];
static long time_shift;
static volatile sig_atomic_t g_stop, g_reload;
static const char *cfg_path;
static int64_t cfg_mtime, sched_mtime, over_mtime;
static int64_t window_base;
static unsigned long overruns, sent_pkts, sent_null;

static void logmsg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static int64_t now_utc(void) { return (int64_t)time(NULL) + time_shift; }

static int64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---------- CRC-32/MPEG-2 ---------- */
static uint32_t crc_tab[256];
static void crc_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i << 24;
        for (int k = 0; k < 8; k++) c = (c & 0x80000000u) ? (c << 1) ^ 0x04C11DB7u : c << 1;
        crc_tab[i] = c;
    }
}
static uint32_t crc32m(const uint8_t *d, int n)
{
    uint32_t c = 0xFFFFFFFFu;
    while (n--) c = (c << 8) ^ crc_tab[(c >> 24) ^ *d++];
    return c;
}

/* ---------- text ---------- */

/* UTF-8 -> ISO 8859-1 (what MSS mode 0x00 carries). Returns byte count. */
static int to_latin1(const char *s, uint8_t *o, int max)
{
    int n = 0;
    const uint8_t *p = (const uint8_t *)(s ? s : "");
    while (*p && n < max) {
        uint32_t c = *p++;
        if (c >= 0xF0 && p[0] && p[1] && p[2]) { c = 0xFFFD; p += 3; }
        else if (c >= 0xE0 && p[0] && p[1]) { c = ((c & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63); p += 2; }
        else if (c >= 0xC0 && p[0]) { c = ((c & 31) << 6) | (p[0] & 63); p += 1; }
        else if (c >= 0x80) c = '?';
        if (c == 0x2018 || c == 0x2019) c = '\'';
        else if (c == 0x201C || c == 0x201D) c = '"';
        else if (c == 0x2013 || c == 0x2014) c = '-';
        else if (c == 0x2026) { if (n + 3 <= max) { o[n++] = '.'; o[n++] = '.'; } c = '.'; }
        if (c < 0x20 || (c >= 0x7F && c < 0xA0)) c = ' ';
        if (c > 0xFF) c = '?';
        o[n++] = (uint8_t)c;
    }
    return n;
}

/* multiple_string_structure, one English string, uncompressed Latin-1 */
static int put_mss(uint8_t *o, const char *text, int maxchars)
{
    uint8_t t[2048];
    if (maxchars > (int)sizeof t) maxchars = sizeof t;
    int len = to_latin1(text, t, maxchars), n = 0, off = 0;
    if (len == 0) { t[0] = ' '; len = 1; }
    o[n++] = 1;
    o[n++] = 'e'; o[n++] = 'n'; o[n++] = 'g';
    o[n++] = (uint8_t)((len + 254) / 255);
    while (off < len) {
        int c = len - off > 255 ? 255 : len - off;
        o[n++] = 0x00;          /* no compression */
        o[n++] = 0x00;          /* mode: Unicode range 0x0000-0x00FF */
        o[n++] = (uint8_t)c;
        memcpy(o + n, t + off, c);
        n += c; off += c;
    }
    return n;
}

/* ---------- config ---------- */
static char *trim(char *s)
{
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    return s;
}

static void cfg_defaults(cfg_t *c)
{
    memset(c, 0, sizeof *c);
    c->tsid = 1; c->eit_count = 8; c->eit_pid_base = 0x1D00; c->ett_pid_base = 0x1E00;
    c->gps_utc_offset = 18; c->ttl = 4; c->ett_enable = 1; c->max_bitrate = 1000; c->filler = 1;
    c->iv_mgt = 150; c->iv_vct = 400; c->iv_stt = 1000;
    c->iv_eit0 = 500; c->iv_eit1 = 3000; c->iv_eitn = 10000;
    c->iv_ett0 = 3000; c->iv_ettn = 15000;
    strcpy(c->output, "udp://239.255.0.1:5000");
}

static int cfg_load(const char *path, cfg_t *c)
{
    FILE *f = fopen(path, "r");
    if (!f) { logmsg("cannot open config %s: %s", path, strerror(errno)); return -1; }
    cfg_defaults(c);
    char line[1024];
    chan_t *ch = NULL;
    int ln = 0, bad = 0;
    while (fgets(line, sizeof line, f)) {
        ln++;
        char *s = trim(line);
        if (!*s || *s == '#' || *s == ';') continue;
        if (!strcasecmp(s, "[channel]")) {
            if (c->nch >= MAX_CH) { logmsg("line %d: too many channels", ln); bad = 1; break; }
            ch = &c->ch[c->nch++];
            ch->service_type = 2; ch->minor = 1;
            continue;
        }
        char *eq = strchr(s, '=');
        if (!eq) { logmsg("line %d: expected key = value", ln); bad = 1; continue; }
        *eq = 0;
        for (char *h = eq + 1; *h; h++)              /* strip trailing " # comment" */
            if (*h == '#' && isspace((unsigned char)h[-1])) { *h = 0; break; }
        char *k = trim(s), *v = trim(eq + 1);
        long n = strtol(v, NULL, 0);
#define STR(dst) snprintf(dst, sizeof dst, "%s", v)
        if (ch) {
            if (!strcmp(k, "name")) STR(ch->name);
            else if (!strcmp(k, "short_name")) STR(ch->short_name);
            else if (!strcmp(k, "epg_id")) STR(ch->epg_id);
            else if (!strcmp(k, "filler_title")) STR(ch->filler_title);
            else if (!strcmp(k, "key")) STR(ch->key);
            else if (!strcmp(k, "major")) ch->major = n;
            else if (!strcmp(k, "minor")) ch->minor = n;
            else if (!strcmp(k, "program")) ch->program = n;
            else if (!strcmp(k, "source_id")) ch->source_id = n;
            else if (!strcmp(k, "pcr_pid")) ch->pcr_pid = n;
            else if (!strcmp(k, "hidden")) ch->hidden = n;
            else if (!strcmp(k, "service_type")) ch->service_type = n;
            else if (!strcmp(k, "es")) {
                if (ch->nes >= MAX_ES) { logmsg("line %d: too many es lines", ln); bad = 1; continue; }
                es_t *e = &ch->es[ch->nes];
                char lang[8] = "";
                int got = sscanf(v, "%i , %i , %3s", &e->type, &e->pid, lang);
                if (got < 2) { logmsg("line %d: es = type,pid[,lang]", ln); bad = 1; continue; }
                memcpy(e->lang, lang, 3);
                ch->nes++;
            } else { logmsg("line %d: unknown channel key '%s'", ln, k); bad = 1; }
        } else {
            if (!strcmp(k, "mode")) {
                if (!strcasecmp(v, "cvct") || !strcasecmp(v, "cable")) c->cable = 1;
                else if (!strcasecmp(v, "tvct") || !strcasecmp(v, "terrestrial")) c->cable = 0;
                else { logmsg("line %d: mode must be tvct or cvct", ln); bad = 1; }
            } else if (!strcmp(k, "modulation")) {
                if (!strcasecmp(v, "8vsb")) c->modulation = 4;
                else if (!strcasecmp(v, "qam64")) c->modulation = 2;
                else if (!strcasecmp(v, "qam256")) c->modulation = 3;
                else { logmsg("line %d: modulation must be 8vsb, qam64 or qam256", ln); bad = 1; }
            }
            else if (!strcmp(k, "tsid")) c->tsid = n;
            else if (!strcmp(k, "output")) STR(c->output);
            else if (!strcmp(k, "interface")) STR(c->iface);
            else if (!strcmp(k, "schedule")) STR(c->schedule);
            else if (!strcmp(k, "state")) STR(c->state);
            else if (!strcmp(k, "status")) STR(c->status);
            else if (!strcmp(k, "guide")) STR(c->guide);
            else if (!strcmp(k, "overrides")) STR(c->overrides);
            else if (!strcmp(k, "ttl")) c->ttl = n;
            else if (!strcmp(k, "bitrate")) c->bitrate = n;
            else if (!strcmp(k, "max_bitrate")) c->max_bitrate = n;
            else if (!strcmp(k, "eit_count")) c->eit_count = n;
            else if (!strcmp(k, "eit_pid_base")) c->eit_pid_base = n;
            else if (!strcmp(k, "ett_pid_base")) c->ett_pid_base = n;
            else if (!strcmp(k, "ett")) c->ett_enable = n;
            else if (!strcmp(k, "filler")) c->filler = n;
            else if (!strcmp(k, "gps_utc_offset")) c->gps_utc_offset = n;
            else if (!strcmp(k, "interval_mgt")) c->iv_mgt = n;
            else if (!strcmp(k, "interval_vct")) c->iv_vct = n;
            else if (!strcmp(k, "interval_stt")) c->iv_stt = n;
            else if (!strcmp(k, "interval_eit0")) c->iv_eit0 = n;
            else if (!strcmp(k, "interval_eit1")) c->iv_eit1 = n;
            else if (!strcmp(k, "interval_eit")) c->iv_eitn = n;
            else if (!strcmp(k, "interval_ett0")) c->iv_ett0 = n;
            else if (!strcmp(k, "interval_ett")) c->iv_ettn = n;
            else { logmsg("line %d: unknown key '%s'", ln, k); bad = 1; }
        }
#undef STR
    }
    fclose(f);
    if (!c->modulation) c->modulation = c->cable ? 3 : 4;
    if (c->eit_count < 4) c->eit_count = 4;
    if (c->eit_count > MAX_EIT) c->eit_count = MAX_EIT;
    if (c->nch == 0) { logmsg("config has no [channel] sections"); bad = 1; }
    if (c->eit_pid_base < 0x30 || c->eit_pid_base + c->eit_count > 0x1FF0 ||
        c->ett_pid_base < 0x30 || c->ett_pid_base + c->eit_count > 0x1FF0) {
        logmsg("eit_pid_base / ett_pid_base out of range"); bad = 1;
    }
    for (int i = 0; i < c->nch; i++) {
        chan_t *h = &c->ch[i];
        if (!h->source_id) h->source_id = i + 1;
        if (!h->name[0]) snprintf(h->name, sizeof h->name, "CH%d", i + 1);
        if (h->major < 1 || h->major > 999 || h->minor < 0 || h->minor > 999) {
            logmsg("channel '%s': major must be 1-999 and minor 0-999", h->name); bad = 1;
        }
        if (h->program < 1 || h->program > 65535) {
            logmsg("channel '%s': program number missing", h->name); bad = 1;
        }
        for (int j = 0; j < i; j++) {
            if (c->ch[j].source_id == h->source_id) { logmsg("channel '%s': duplicate source_id", h->name); bad = 1; }
            if (c->ch[j].major == h->major && c->ch[j].minor == h->minor) {
                logmsg("channel '%s': duplicate channel number %d.%d", h->name, h->major, h->minor); bad = 1;
            }
        }
    }
    return bad ? -1 : 0;
}

/* ---------- schedule ---------- */
static void ev_free(void)
{
    for (int i = 0; i < nev; i++) { free(ev[i].title); free(ev[i].desc); free(ev[i].orig); }
    nev = 0;
}

static int ev_cmp(const void *a, const void *b)
{
    const ev_t *x = a, *y = b;
    if (x->ch != y->ch) return x->ch - y->ch;
    return x->start < y->start ? -1 : x->start > y->start;
}

static ev_t *ev_new(int ch, int64_t st, int dur, const char *title, const char *desc)
{
    if (nev == evcap) { evcap = evcap ? evcap * 2 : 1024; ev = realloc(ev, evcap * sizeof *ev); }
    ev_t *e = &ev[nev++];
    e->ch = ch; e->start = st; e->dur = dur;
    e->id = (int)((st / 60) & 0x3FFF);           /* stable across restarts */
    e->title = strdup(title);
    e->desc = strdup(desc);
    e->orig = NULL;
    e->filler = 0;
    return e;
}

/* Fill every gap in a channel's guide with "<name> Programming" blocks that end on
 * the hour, so a channel with missing or no data never shows an empty guide. */
static void fill_gaps(int64_t lo, int64_t hi)
{
    int real = nev;
    for (int c = 0; c < cfg.nch; c++) {
        char title[160];
        if (cfg.ch[c].filler_title[0]) snprintf(title, sizeof title, "%s", cfg.ch[c].filler_title);
        else snprintf(title, sizeof title, "%.120s Programming", cfg.ch[c].name);
        int64_t t = lo;
        for (int i = 0; i <= real; i++) {
            if (i < real && ev[i].ch != c) continue;
            int64_t gap_end = i < real ? ev[i].start : hi;
            if (gap_end > hi) gap_end = hi;
            while (gap_end - t >= 60) {
                int64_t end = t - t % 3600 + 3600;
                if (end > gap_end) end = gap_end;
                ev_new(c, t, (int)(end - t), title, "")->filler = 1;
                t = end;
            }
            if (i < real && ev[i].start + ev[i].dur > t) t = ev[i].start + ev[i].dur;
        }
    }
    qsort(ev, nev, sizeof *ev, ev_cmp);
}

/* Local edits made on the box. TSV: channel key, start, title as the feed had it, new title, new description.
 * An edit applies only while the programme at that time still has the title it was made
 * against, so when the feed replaces the programme the edit drops away by itself. */
static void apply_overrides(void)
{
    FILE *f = cfg.overrides[0] ? fopen(cfg.overrides, "r") : NULL;
    if (!f) return;
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) > 0) {
        char *fld[5] = { 0 }, *p = line;
        line[strcspn(line, "\r\n")] = 0;
        for (int i = 0; i < 5 && p; i++) {
            fld[i] = p;
            p = i < 4 ? strchr(p, '\t') : NULL;
            if (p) *p++ = 0;
        }
        if (!fld[3] || !fld[0][0] || fld[0][0] == '#') continue;
        int64_t st = strtoll(fld[1], NULL, 10);
        for (int i = 0; i < nev; i++) {
            ev_t *e = &ev[i];
            if (e->start != st || e->orig || strcmp(cfg.ch[e->ch].key, fld[0]) || strcmp(e->title, fld[2])) continue;
            e->orig = e->title;
            e->title = strdup(fld[3][0] ? fld[3] : fld[2]);
            free(e->desc);
            e->desc = strdup(fld[4] ? fld[4] : "");
        }
    }
    free(line);
    fclose(f);
}

static void json_raw(FILE *f, const char *s)
{
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (*p == '"' || *p == '\\') { fputc('\\', f); fputc(*p, f); }
        else if (*p < 0x20) fputc(' ', f);
        else fputc(*p, f);
    }
    fputc('"', f);
}

/* text exactly as the TV gets it: cut to length and reduced to Latin-1 */
static void json_sent(FILE *f, const char *s, int maxchars)
{
    uint8_t t[2048];
    int n = to_latin1(s, t, maxchars > (int)sizeof t ? (int)sizeof t : maxchars);
    fputc('"', f);
    for (int i = 0; i < n; i++) {
        if (t[i] == '"' || t[i] == '\\') { fputc('\\', f); fputc(t[i], f); }
        else if (t[i] < 0x80) fputc(t[i], f);
        else { fputc(0xC0 | (t[i] >> 6), f); fputc(0x80 | (t[i] & 0x3F), f); }
    }
    fputc('"', f);
}

/* The guide as it is being sent, for the GUI grid. */
static void guide_write(void)
{
    if (!cfg.guide[0]) return;
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s.tmp", cfg.guide);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "{\"window_start\":%lld,\"hours\":%d,\"generated\":%lld,\"descriptions\":%s,\"channels\":[",
            (long long)window_base, cfg.eit_count * 3, (long long)now_utc(), cfg.ett_enable ? "true" : "false");
    for (int c = 0; c < cfg.nch; c++) {
        fprintf(f, "%s{\"key\":", c ? "," : "");
        json_raw(f, cfg.ch[c].key);
        fprintf(f, ",\"name\":");
        json_raw(f, cfg.ch[c].name);
        fprintf(f, ",\"major\":%d,\"minor\":%d,\"events\":[", cfg.ch[c].major, cfg.ch[c].minor);
        int first = 1;
        for (int i = 0; i < nev; i++) {
            ev_t *e = &ev[i];
            if (e->ch != c) continue;
            fprintf(f, "%s{\"start\":%lld,\"dur\":%d,\"title\":", first ? "" : ",", (long long)e->start, e->dur);
            first = 0;
            json_sent(f, e->title, 120);
            fprintf(f, ",\"desc\":");
            json_sent(f, cfg.ett_enable ? e->desc : "", 1000);
            fprintf(f, ",\"feed_title\":");
            json_raw(f, e->orig ? e->orig : e->title);
            fprintf(f, ",\"filler\":%s,\"edited\":%s}", e->filler ? "true" : "false", e->orig ? "true" : "false");
        }
        fprintf(f, "]}");
    }
    fprintf(f, "]}\n");
    fclose(f);
    rename(tmp, cfg.guide);
}

/* TSV: epg_id <tab> start_unix_utc <tab> duration_seconds <tab> title <tab> description */
static void sched_load(void)
{
    ev_free();
    int64_t lo = window_base, hi = window_base + (int64_t)cfg.eit_count * WINDOW;
    FILE *f = cfg.schedule[0] ? fopen(cfg.schedule, "r") : NULL;
    if (cfg.schedule[0] && !f) logmsg("schedule %s not readable: %s", cfg.schedule, strerror(errno));
    char *line = NULL;
    size_t cap = 0;
    while (f && getline(&line, &cap, f) > 0) {
        char *fld[5] = { 0 }, *p = line;
        line[strcspn(line, "\r\n")] = 0;
        for (int i = 0; i < 5 && p; i++) {
            fld[i] = p;
            p = i < 4 ? strchr(p, '\t') : NULL;
            if (p) *p++ = 0;
        }
        if (!fld[3] || fld[0][0] == '#') continue;
        int64_t st = strtoll(fld[1], NULL, 10);
        int dur = atoi(fld[2]);
        if (dur <= 0 || st + dur <= lo || st >= hi) continue;
        if (dur > 0xFFFFF) dur = 0xFFFFF;
        for (int c = 0; c < cfg.nch; c++) {
            if (strcmp(cfg.ch[c].epg_id, fld[0])) continue;
            ev_new(c, st, dur, fld[3], fld[4] ? fld[4] : "");
        }
    }
    free(line);
    if (f) fclose(f);
    qsort(ev, nev, sizeof *ev, ev_cmp);
    int w = 0;                                   /* drop same-minute duplicates */
    for (int i = 0; i < nev; i++) {
        if (w && ev[w - 1].ch == ev[i].ch && ev[w - 1].id == ev[i].id) { free(ev[i].title); free(ev[i].desc); continue; }
        ev[w++] = ev[i];
    }
    nev = w;
    if (cfg.filler) fill_gaps(lo, hi);
    apply_overrides();
}

/* ---------- sections ---------- */
static void slot_clear(slot_t *s)
{
    for (int i = 0; i < s->nsec; i++) free(s->sec[i].d);
    s->nsec = 0; s->bytes = 0; s->pkts = 0;
}

static int sec_head(uint8_t *b, int tid, int ext, int secnum)
{
    b[0] = tid; b[1] = 0xF0; b[2] = 0;
    b[3] = ext >> 8; b[4] = ext;
    b[5] = 0xC1;                 /* version filled in at finalize */
    b[6] = secnum; b[7] = 0;     /* last_section_number patched later */
    b[8] = 0;                    /* protocol_version */
    return 9;
}

/* len = bytes so far, without the CRC */
static void slot_add(slot_t *s, const uint8_t *b, int len)
{
    if (s->nsec == s->cap) { s->cap = s->cap ? s->cap * 2 : 8; s->sec = realloc(s->sec, s->cap * sizeof *s->sec); }
    int total = len + 4, sl = total - 3;
    uint8_t *d = malloc(total);
    memcpy(d, b, len);
    d[1] = 0xF0 | (sl >> 8); d[2] = sl;
    s->sec[s->nsec].d = d; s->sec[s->nsec].len = total;
    s->nsec++;
}

static void slot_set_last(slot_t *s, int first, int last)
{
    for (int i = first; i < s->nsec; i++) s->sec[i].d[7] = last;
}

/* decide the version from the content, then stamp version + CRC on every section */
static int slot_finalize(slot_t *s)
{
    uint32_t h = 2166136261u;
    int changed = 0;
    for (int i = 0; i < s->nsec; i++) {
        for (int k = 0; k < s->sec[i].len - 4; k++) h = (h ^ s->sec[i].d[k]) * 16777619u;
        h = (h ^ 0xA5) * 16777619u;
    }
    if (!s->have) {
        /* no history: start somewhere a TV is unlikely to have cached */
        s->version = (int)((time(NULL) / 61) & 31);
        s->have = 1; changed = 1;
    } else if (h != s->hash) {
        s->version = (s->version + 1) & 31;
        changed = 1;
    }
    s->hash = h;
    s->bytes = 0; s->pkts = 0;
    for (int i = 0; i < s->nsec; i++) {
        uint8_t *d = s->sec[i].d;
        int len = s->sec[i].len;
        d[5] = 0xC1 | (s->version << 1);
        uint32_t c = crc32m(d, len - 4);
        d[len - 4] = c >> 24; d[len - 3] = c >> 16; d[len - 2] = c >> 8; d[len - 1] = c;
        s->bytes += len;
        s->pkts += (len + 1 + 183) / 184;
    }
    return changed;
}

static void build_vct(void)
{
    slot_t *s = &slot[S_VCT];
    slot_clear(s);
    uint8_t b[SEC_MAX], e[512];
    int n = sec_head(b, cfg.cable ? 0xC9 : 0xC8, cfg.tsid, 0), cnt_pos = n++, cnt = 0, secnum = 0;
    for (int i = 0; i < cfg.nch; i++) {
        chan_t *c = &cfg.ch[i];
        uint8_t nm[128];
        int m = 0, nl = to_latin1(c->name, nm, sizeof nm);
        uint8_t sn[8];
        int sl = c->short_name[0] ? to_latin1(c->short_name, sn, 7) : (memcpy(sn, nm, nl < 7 ? nl : 7), nl < 7 ? nl : 7);
        for (int k = 0; k < 7; k++) { e[m++] = 0; e[m++] = k < sl ? sn[k] : 0; }
        e[m++] = 0xF0 | (c->major >> 6);
        e[m++] = ((c->major & 0x3F) << 2) | (c->minor >> 8);
        e[m++] = c->minor;
        e[m++] = cfg.modulation;
        e[m++] = 0; e[m++] = 0; e[m++] = 0; e[m++] = 0;           /* carrier_frequency (deprecated) */
        e[m++] = cfg.tsid >> 8; e[m++] = cfg.tsid;
        e[m++] = c->program >> 8; e[m++] = c->program;
        /* ETM_location 00, access_controlled 0, hidden, [reserved 11 | path_select 0, out_of_band 0], hide_guide */
        e[m++] = (c->hidden ? 0x10 : 0) | (cfg.cable ? 0x00 : 0x0C) | (c->hidden ? 0x02 : 0) | 0x01;
        e[m++] = 0xC0 | (c->service_type & 0x3F);
        e[m++] = c->source_id >> 8; e[m++] = c->source_id;
        int dl_pos = m; m += 2;
        if (nl > 7 || c->short_name[0]) {                           /* extended channel name */
            e[m++] = 0xA0;
            int lp = m++;
            e[lp] = put_mss(e + m, c->name, 100);
            m += e[lp];
        }
        if (c->nes) {                                               /* service location */
            e[m++] = 0xA1; e[m++] = 3 + 6 * c->nes;
            int pcr = c->pcr_pid ? c->pcr_pid : 0x1FFF;
            e[m++] = 0xE0 | (pcr >> 8); e[m++] = pcr;
            e[m++] = c->nes;
            for (int k = 0; k < c->nes; k++) {
                e[m++] = c->es[k].type;
                e[m++] = 0xE0 | (c->es[k].pid >> 8); e[m++] = c->es[k].pid;
                e[m++] = c->es[k].lang[0]; e[m++] = c->es[k].lang[1]; e[m++] = c->es[k].lang[2];
            }
        }
        int dl = m - dl_pos - 2;
        e[dl_pos] = 0xFC | (dl >> 8); e[dl_pos + 1] = dl;
        if (n + m + 2 + 4 > SEC_MAX) {                              /* start another section */
            b[cnt_pos] = cnt; b[n++] = 0xFC; b[n++] = 0;
            slot_add(s, b, n);
            n = sec_head(b, cfg.cable ? 0xC9 : 0xC8, cfg.tsid, ++secnum); cnt_pos = n++; cnt = 0;
        }
        memcpy(b + n, e, m); n += m; cnt++;
    }
    b[cnt_pos] = cnt; b[n++] = 0xFC; b[n++] = 0;                    /* additional_descriptors_length */
    slot_add(s, b, n);
    slot_set_last(s, 0, secnum);
}

static void build_eit_ett(int k)
{
    slot_t *se = &slot[S_EIT + k], *st = &slot[S_ETT + k];
    slot_clear(se); slot_clear(st);
    int64_t ws = window_base + (int64_t)k * WINDOW, we = ws + WINDOW;
    static uint8_t b[SEC_MAX_BIG], e[600], t[SEC_MAX_BIG];
    int ett_n = 0;
    for (int c = 0; c < cfg.nch; c++) {
        int first = se->nsec, secnum = 0;
        int n = sec_head(b, 0xCB, cfg.ch[c].source_id, 0), cnt_pos = n++, cnt = 0;
        for (int i = 0; i < nev; i++) {
            ev_t *v = &ev[i];
            if (v->ch != c || v->start >= we || v->start + v->dur <= ws) continue;
            int has_ett = cfg.ett_enable && v->desc[0];
            uint32_t gps = (uint32_t)(v->start - GPS_EPOCH + cfg.gps_utc_offset);
            int m = 0;
            e[m++] = 0xC0 | (v->id >> 8); e[m++] = v->id;
            e[m++] = gps >> 24; e[m++] = gps >> 16; e[m++] = gps >> 8; e[m++] = gps;
            e[m++] = 0xC0 | (has_ett ? 0x10 : 0) | (v->dur >> 16);
            e[m++] = v->dur >> 8; e[m++] = v->dur;
            int tl = m++;
            e[tl] = put_mss(e + m, v->title, 120);
            m += e[tl];
            e[m++] = 0xF0; e[m++] = 0;                              /* no event descriptors */
            if (n + m + 4 > SEC_MAX_BIG || cnt == 255) {
                b[cnt_pos] = cnt;
                slot_add(se, b, n);
                n = sec_head(b, 0xCB, cfg.ch[c].source_id, ++secnum); cnt_pos = n++; cnt = 0;
            }
            memcpy(b + n, e, m); n += m; cnt++;
            if (has_ett) {
                int q = sec_head(t, 0xCC, ett_n++, 0);
                uint32_t etm = ((uint32_t)cfg.ch[c].source_id << 16) | ((uint32_t)v->id << 2) | 2;
                t[q++] = etm >> 24; t[q++] = etm >> 16; t[q++] = etm >> 8; t[q++] = etm;
                q += put_mss(t + q, v->desc, 1000);
                slot_add(st, t, q);
            }
        }
        b[cnt_pos] = cnt;
        slot_add(se, b, n);
        slot_set_last(se, first, secnum);
    }
}

static void build_mgt(void)
{
    slot_t *s = &slot[S_MGT];
    slot_clear(s);
    uint8_t b[SEC_MAX];
    int n = sec_head(b, 0xC7, 0, 0), cnt_pos = n, cnt = 0;
    n += 2;
#define ENTRY(type, sl) do { \
        b[n++] = (type) >> 8; b[n++] = (type); \
        b[n++] = 0xE0 | ((sl)->pid >> 8); b[n++] = (sl)->pid; \
        b[n++] = 0xE0 | (sl)->version; \
        b[n++] = (sl)->bytes >> 24; b[n++] = (sl)->bytes >> 16; b[n++] = (sl)->bytes >> 8; b[n++] = (sl)->bytes; \
        b[n++] = 0xF0; b[n++] = 0; cnt++; } while (0)
    ENTRY(cfg.cable ? 0x0002 : 0x0000, &slot[S_VCT]);
    for (int k = 0; k < cfg.eit_count; k++) ENTRY(0x0100 + k, &slot[S_EIT + k]);
    for (int k = 0; k < cfg.eit_count; k++)
        if (slot[S_ETT + k].nsec) ENTRY(0x0200 + k, &slot[S_ETT + k]);
#undef ENTRY
    b[cnt_pos] = cnt >> 8; b[cnt_pos + 1] = cnt;
    b[n++] = 0xF0; b[n++] = 0;
    slot_add(s, b, n);
}

/* ---------- state (table versions survive restarts) ---------- */
static void state_load(void)
{
    if (!cfg.state[0]) return;
    FILE *f = fopen(cfg.state, "r");
    if (!f) return;
    char name[32];
    int ver;
    unsigned hash;
    while (fscanf(f, "%31s %d %x", name, &ver, &hash) == 3)
        for (int i = 0; i < S_COUNT; i++)
            if (!strcmp(slot[i].name, name)) { slot[i].version = ver & 31; slot[i].hash = hash; slot[i].have = 1; }
    fclose(f);
}

static void state_save(void)
{
    if (!cfg.state[0]) return;
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s.tmp", cfg.state);
    FILE *f = fopen(tmp, "w");
    if (!f) { logmsg("cannot write state %s: %s", tmp, strerror(errno)); return; }
    for (int i = 0; i < S_COUNT; i++)
        if (slot[i].have) fprintf(f, "%s %d %08x\n", slot[i].name, slot[i].version, slot[i].hash);
    fclose(f);
    rename(tmp, cfg.state);
}

/* ---------- output ---------- */
static int sock = -1;
static double pps;      /* output packets per second */

static int out_open(void)
{
    char host[100];
    int port;
    if (sscanf(cfg.output, "udp://%99[^:]:%d", host, &port) != 2) { logmsg("output must be udp://address:port"); return -1; }
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1) { logmsg("bad output address %s", host); return -1; }
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    unsigned char ttl = cfg.ttl;
    setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    if (cfg.iface[0]) {
        struct in_addr ia;
        if (inet_pton(AF_INET, cfg.iface, &ia) == 1) setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, &ia, sizeof ia);
        else logmsg("interface must be the local IP address of the output NIC; ignoring '%s'", cfg.iface);
    }
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0) { logmsg("connect: %s", strerror(errno)); close(s); return -1; }
    if (sock >= 0) close(sock);
    sock = s;
    return 0;
}

static uint8_t *q_push(queue_t *q)
{
    if (q->len == QMAX) { q->head = (q->head + 1) % QMAX; q->len--; }
    uint8_t *p = q->pkt[(q->head + q->len) % QMAX];
    q->len++;
    return p;
}

static int q_pop(queue_t *q, uint8_t *out)
{
    if (!q->len) return 0;
    memcpy(out, q->pkt[q->head], 188);
    q->head = (q->head + 1) % QMAX; q->len--;
    return 1;
}

static queue_t *q_for(int pid) { return (pid == PSIP_PID || pid == cfg.eit_pid_base) ? &q_hi : &q_lo; }

static void q_section(int pid, const uint8_t *d, int len)
{
    queue_t *q = q_for(pid);
    int off = 0, first = 1;
    while (off < len) {
        uint8_t *p = q_push(q);
        int n = 4;
        p[0] = 0x47;
        p[1] = (first ? 0x40 : 0) | (pid >> 8);
        p[2] = pid;
        p[3] = 0x10 | (cc[pid]++ & 15);
        if (first) { p[n++] = 0; first = 0; }                       /* pointer_field */
        int c = 188 - n;
        if (c > len - off) c = len - off;
        memcpy(p + n, d + off, c);
        memset(p + n + c, 0xFF, 188 - n - c);
        off += c;
    }
}

static void q_stt(void)
{
    uint8_t b[32];
    int n = sec_head(b, 0xCD, 0, 0);
    uint32_t gps = (uint32_t)(now_utc() - GPS_EPOCH + cfg.gps_utc_offset);
    b[n++] = gps >> 24; b[n++] = gps >> 16; b[n++] = gps >> 8; b[n++] = gps;
    b[n++] = cfg.gps_utc_offset;
    b[n++] = 0x60; b[n++] = 0x00;                                   /* not in daylight saving */
    int sl = n + 4 - 3;
    b[1] = 0xF0 | (sl >> 8); b[2] = sl;
    uint32_t c = crc32m(b, n);
    b[n++] = c >> 24; b[n++] = c >> 16; b[n++] = c >> 8; b[n++] = c;
    q_section(PSIP_PID, b, n);
}

static void status_write(void)
{
    if (!cfg.status[0]) return;
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s.tmp", cfg.status);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "{\"time\":%lld,\"window_start\":%lld,\"events\":%d,\"bitrate\":%d,\"overruns\":%lu,"
            "\"mgt_version\":%d,\"vct_version\":%d,\"eit_versions\":[",
            (long long)now_utc(), (long long)window_base, nev, (int)(pps * 1504), overruns,
            slot[S_MGT].version, slot[S_VCT].version);
    for (int k = 0; k < cfg.eit_count; k++) fprintf(f, "%s%d", k ? "," : "", slot[S_EIT + k].version);
    fprintf(f, "]}\n");
    fclose(f);
    rename(tmp, cfg.status);
}

static void rebuild(const char *why)
{
    window_base = now_utc() - now_utc() % WINDOW;
    sched_load();
    guide_write();
    int changed = 0;
    slot[S_MGT].pid = slot[S_VCT].pid = PSIP_PID;
    slot[S_MGT].interval = cfg.iv_mgt; slot[S_VCT].interval = cfg.iv_vct;
    build_vct();
    changed += slot_finalize(&slot[S_VCT]);
    for (int k = 0; k < MAX_EIT; k++) {
        slot_t *e = &slot[S_EIT + k], *t = &slot[S_ETT + k];
        if (k >= cfg.eit_count) { slot_clear(e); slot_clear(t); continue; }
        e->pid = cfg.eit_pid_base + k; t->pid = cfg.ett_pid_base + k;
        e->interval = k == 0 ? cfg.iv_eit0 : k == 1 ? cfg.iv_eit1 : cfg.iv_eitn;
        t->interval = k == 0 ? cfg.iv_ett0 : cfg.iv_ettn;
        build_eit_ett(k);
        changed += slot_finalize(e);
        if (t->nsec || t->have) changed += slot_finalize(t);
    }
    build_mgt();
    changed += slot_finalize(&slot[S_MGT]);
    if (changed) state_save();

    double need = 1000.0 / cfg.iv_stt;
    for (int i = 0; i < S_COUNT; i++)
        if (slot[i].nsec && slot[i].interval > 0) need += slot[i].pkts * 1000.0 / slot[i].interval;
    double want = need * 1.5 + 35;
    if (cfg.bitrate > 0) pps = cfg.bitrate * 1000.0 / 1504;
    else {
        pps = want;
        if (cfg.max_bitrate > 0 && pps > cfg.max_bitrate * 1000.0 / 1504) pps = cfg.max_bitrate * 1000.0 / 1504;
    }
    if (pps < need)
        logmsg("NOTE: tables need %.0f kb/s at the configured intervals but output is %.0f kb/s; "
               "far-ahead guide tables will repeat more slowly", need * 1.504, pps * 1.504);
    logmsg("rebuild (%s): %d channels, %d events, window %lld, MGT v%d, VCT v%d, EIT-0 v%d, %d tables changed, output %.0f kb/s",
           why, cfg.nch, nev, (long long)window_base, slot[S_MGT].version, slot[S_VCT].version,
           slot[S_EIT].version, changed, pps * 1.504);
    status_write();
}

/* nanosecond stamp, so two saves within the same second are both noticed */
static int64_t mtime_of(const char *p)
{
    struct stat st;
    return (*p && stat(p, &st) == 0) ? (int64_t)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec : 0;
}

static void on_sig(int s) { if (s == SIGHUP) g_reload = 1; else g_stop = 1; }

/* ---------- probe: read PAT + PMTs from a UDP transport stream ---------- */
#define PROBE_MAX_PROG 64

typedef struct { int pid, len, need; uint8_t buf[4096 + 188]; int done; } asm_t;

typedef struct {
    int number, pmt_pid, pcr_pid, nes, got;
    struct { int type, pid; char lang[4]; char codec[20]; } es[16];
    asm_t a;
} pprog_t;

/* feed one TS packet into a section assembler; returns 1 when a full section is held */
static int asm_feed(asm_t *a, const uint8_t *p)
{
    if (a->done) return 1;
    int pusi = p[1] & 0x40, afc = (p[3] >> 4) & 3, off = 4;
    if (!(afc & 1)) return 0;
    if (afc & 2) off += 1 + p[4];
    if (off >= 188) return 0;
    if (pusi) {
        int ptr = p[off++];
        if (a->len > 0 && a->need > 0 && a->len < a->need) {           /* tail of the previous section */
            int c = ptr; if (c > 188 - off) c = 188 - off;
            if (a->len + c <= (int)sizeof a->buf) { memcpy(a->buf + a->len, p + off, c); a->len += c; }
            if (a->len >= a->need) { a->done = 1; return 1; }
        }
        off += ptr;
        if (off >= 188) return 0;
        a->len = 0; a->need = 0;
    } else if (a->len == 0) return 0;                                  /* wait for a section start */
    int c = 188 - off;
    if (a->len + c > (int)sizeof a->buf) { a->len = 0; return 0; }
    memcpy(a->buf + a->len, p + off, c);
    a->len += c;
    if (!a->need && a->len >= 3) {
        if (a->buf[0] == 0xFF) { a->len = 0; return 0; }
        a->need = (((a->buf[1] & 0x0F) << 8) | a->buf[2]) + 3;
    }
    if (a->need && a->len >= a->need) {
        if (crc32m(a->buf, a->need) != 0) { a->len = 0; a->need = 0; return 0; }
        a->done = 1;
        return 1;
    }
    return 0;
}

static const char *codec_name(int t)
{
    switch (t) {
    case 0x01: return "MPEG-1 video"; case 0x02: return "MPEG-2 video";
    case 0x03: case 0x04: return "MPEG audio"; case 0x0F: return "AAC";
    case 0x11: return "AAC (LATM)"; case 0x1B: return "H.264";
    case 0x24: return "HEVC"; case 0x81: return "AC-3"; case 0x87: return "E-AC-3";
    case 0x86: return "SCTE-35"; default: return "";
    }
}

static int probe(const char *url, int wait_s, const char *iface)
{
    char host[100];
    int port;
    if (sscanf(url, "udp://%99[^:]:%d", host, &port) != 2) { fprintf(stderr, "probe: url must be udp://address:port\n"); return 2; }
    if (host[0] == '@') memmove(host, host + 1, strlen(host));
    struct in_addr grp;
    if (inet_pton(AF_INET, host, &grp) != 1) { fprintf(stderr, "probe: bad address %s\n", host); return 2; }
    int s = socket(AF_INET, SOCK_DGRAM, 0), one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
    setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
    int multicast = (ntohl(grp.s_addr) >> 28) == 0xE;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
    a.sin_addr.s_addr = multicast ? grp.s_addr : htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&a, sizeof a) < 0) { fprintf(stderr, "probe: bind: %s\n", strerror(errno)); return 1; }
    if (multicast) {
        struct ip_mreq m = { .imr_multiaddr = grp };
        m.imr_interface.s_addr = htonl(INADDR_ANY);
        if (iface && *iface) inet_pton(AF_INET, iface, &m.imr_interface);
        if (setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m) < 0) { fprintf(stderr, "probe: join: %s\n", strerror(errno)); return 1; }
    }
    struct timeval tv = { 0, 200000 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    static asm_t pat;
    static pprog_t prog[PROBE_MAX_PROG];
    int nprog = 0, tsid = -1, got_all = 0;
    long npk = 0;
    uint8_t d[65536];
    int64_t end = mono_ms() + wait_s * 1000LL;
    while (mono_ms() < end && !got_all) {
        ssize_t n = recv(s, d, sizeof d, 0);
        if (n < 188) continue;
        int off = (n % 188 == 12 && d[12] == 0x47) ? 12 : 0;          /* RTP header */
        for (; off + 188 <= n; off += 188) {
            const uint8_t *p = d + off;
            if (p[0] != 0x47) break;
            npk++;
            int pid = ((p[1] & 0x1F) << 8) | p[2];
            if (pid == 0 && tsid < 0 && asm_feed(&pat, p) && pat.buf[0] == 0x00) {
                tsid = (pat.buf[3] << 8) | pat.buf[4];
                for (int i = 8; i + 4 <= pat.need - 4 && nprog < PROBE_MAX_PROG; i += 4) {
                    int num = (pat.buf[i] << 8) | pat.buf[i + 1];
                    if (!num) continue;
                    prog[nprog].number = num;
                    prog[nprog].pmt_pid = ((pat.buf[i + 2] & 0x1F) << 8) | pat.buf[i + 3];
                    nprog++;
                }
            } else if (pid == 0 && tsid < 0 && pat.done) { pat.done = 0; pat.len = 0; pat.need = 0; }
            for (int k = 0; k < nprog; k++) {
                pprog_t *g = &prog[k];
                if (g->got || g->pmt_pid != pid || !asm_feed(&g->a, p)) continue;
                const uint8_t *b = g->a.buf;
                if (b[0] != 0x02 || ((b[3] << 8) | b[4]) != g->number) { g->a.done = 0; g->a.len = 0; g->a.need = 0; continue; }
                g->pcr_pid = ((b[8] & 0x1F) << 8) | b[9];
                int i = 12 + (((b[10] & 0x0F) << 8) | b[11]), stop = g->a.need - 4;
                while (i + 5 <= stop && g->nes < 16) {
                    int type = b[i], epid = ((b[i + 1] & 0x1F) << 8) | b[i + 2];
                    int il = ((b[i + 3] & 0x0F) << 8) | b[i + 4], j = i + 5, je = j + il;
                    const char *codec = codec_name(type);
                    char lang[4] = "";
                    for (; j + 2 <= je && je <= stop; j += 2 + b[j + 1]) {
                        int tag = b[j], dl = b[j + 1];
                        if (tag == 0x0A && dl >= 3) { memcpy(lang, b + j + 2, 3); lang[3] = 0; }
                        if (type == 0x06) {
                            if (tag == 0x6A) codec = "AC-3";
                            else if (tag == 0x7A) codec = "E-AC-3";
                            else if (tag == 0x05 && dl >= 4 && !memcmp(b + j + 2, "AC-3", 4)) codec = "AC-3";
                            else if (tag == 0x59) codec = "DVB subtitles";
                            else if (tag == 0x56) codec = "Teletext";
                        }
                    }
                    for (int q = 0; q < 3; q++) if (lang[q] && !isalpha((unsigned char)lang[q])) lang[0] = 0;
                    g->es[g->nes].type = type; g->es[g->nes].pid = epid;
                    memcpy(g->es[g->nes].lang, lang, 4);
                    snprintf(g->es[g->nes].codec, sizeof g->es[0].codec, "%s", codec);
                    g->nes++;
                    i = je;
                }
                g->got = 1;
            }
            if (tsid >= 0) { got_all = nprog > 0; for (int k = 0; k < nprog; k++) if (!prog[k].got) got_all = 0; }
        }
    }
    close(s);
    printf("{\"url\":\"%s\",\"packets\":%ld,\"tsid\":%d,\"programs\":[", url, npk, tsid);
    int first = 1;
    for (int k = 0; k < nprog; k++) {
        pprog_t *g = &prog[k];
        if (!g->got) continue;
        printf("%s{\"program\":%d,\"pmt_pid\":%d,\"pcr_pid\":%d,\"streams\":[", first ? "" : ",", g->number, g->pmt_pid, g->pcr_pid);
        first = 0;
        for (int e = 0; e < g->nes; e++)
            printf("%s{\"type\":%d,\"pid\":%d,\"lang\":\"%s\",\"codec\":\"%s\"}", e ? "," : "",
                   g->es[e].type, g->es[e].pid, g->es[e].lang, g->es[e].codec);
        printf("]}");
    }
    printf("]}\n");
    return npk == 0 ? 3 : (first ? 4 : 0);
}

int main(int argc, char **argv)
{
    int opt, probe_wait = 4;
    const char *probe_url = NULL, *probe_if = NULL;
    while ((opt = getopt(argc, argv, "c:t:p:w:i:V")) != -1) {
        if (opt == 'V') { printf("psipgen %d\n", PSIPGEN_VERSION); return 0; }
        if (opt == 'c') cfg_path = optarg;
        else if (opt == 't') time_shift = atol(optarg);
        else if (opt == 'p') probe_url = optarg;
        else if (opt == 'w') probe_wait = atoi(optarg);
        else if (opt == 'i') probe_if = optarg;
        else cfg_path = NULL;
    }
    crc_init();
    if (probe_url) return probe(probe_url, probe_wait < 1 ? 1 : probe_wait > 30 ? 30 : probe_wait, probe_if);
    if (!cfg_path) {
        fprintf(stderr, "usage: psipgen -c config [-t time_shift_seconds]\n"
                        "       psipgen -p udp://address:port [-w seconds] [-i local_ip]\n");
        return 2;
    }
    if (cfg_load(cfg_path, &cfg) < 0) return 1;
    strcpy(slot[S_MGT].name, "mgt");
    strcpy(slot[S_VCT].name, "vct");
    for (int k = 0; k < MAX_EIT; k++) {
        snprintf(slot[S_EIT + k].name, sizeof slot[0].name, "eit%d", k);
        snprintf(slot[S_ETT + k].name, sizeof slot[0].name, "ett%d", k);
    }
    state_load();
    if (out_open() < 0) return 1;
    signal(SIGHUP, on_sig); signal(SIGTERM, on_sig); signal(SIGINT, on_sig);
    cfg_mtime = mtime_of(cfg_path); sched_mtime = mtime_of(cfg.schedule); over_mtime = mtime_of(cfg.overrides);
    logmsg("psipgen: %s, TSID 0x%04X, output %s, EIT PIDs 0x%04X-0x%04X, ETT PIDs 0x%04X-0x%04X",
           cfg.cable ? "cable VCT" : "terrestrial VCT", cfg.tsid, cfg.output,
           cfg.eit_pid_base, cfg.eit_pid_base + cfg.eit_count - 1,
           cfg.ett_pid_base, cfg.ett_pid_base + cfg.eit_count - 1);
    rebuild("start");

    int64_t t0 = mono_ms(), last = t0, stt_due = t0, check_due = t0 + 2000, warn_due = 0;
    for (int i = 0; i < S_COUNT; i++) slot[i].due = t0 + (i * 37) % 400;
    double acc = 0;
    unsigned turn = 0;
    uint8_t dgram[7 * 188];

    while (!g_stop) {
        int64_t now = mono_ms();

        if (now >= check_due || g_reload) {
            check_due = now + 2000;
            int64_t cm = mtime_of(cfg_path), sm = mtime_of(cfg.schedule), om = mtime_of(cfg.overrides);
            if (g_reload || cm != cfg_mtime) {
                static cfg_t nc;
                if (cfg_load(cfg_path, &nc) == 0) {
                    int reopen = strcmp(nc.output, cfg.output) || strcmp(nc.iface, cfg.iface) || nc.ttl != cfg.ttl;
                    cfg = nc;
                    if (reopen) out_open();
                    rebuild("config changed");
                } else logmsg("config reload failed; keeping the running configuration");
                cfg_mtime = cm; sched_mtime = mtime_of(cfg.schedule); over_mtime = mtime_of(cfg.overrides); g_reload = 0;
            } else if (sm != sched_mtime) {
                sched_mtime = sm;
                rebuild("schedule changed");
            } else if (om != over_mtime) {
                over_mtime = om;
                rebuild("local edit");
            } else if (now_utc() - now_utc() % WINDOW != window_base) {
                rebuild("3-hour window rolled");
            }
        }

        if (now >= stt_due && q_hi.len < QMAX - 2) {
            q_stt(); stt_due += cfg.iv_stt;
            if (stt_due < now) stt_due = now + cfg.iv_stt;
        }
        /* Send due tables, longest-waiting first. A table is queued only while the
         * backlog is short, so when the bit rate is tight the cycles stretch
         * (fairly, across all tables) instead of packets being lost. */
        for (;;) {
            slot_t *best = NULL;
            for (int i = 0; i < S_COUNT; i++) {
                slot_t *s = &slot[i];
                if (!s->nsec || now < s->due) continue;
                queue_t *q = q_for(s->pid);
                if (q->len + s->pkts > QMAX - 8 || q->len > pps * (q == &q_hi ? 0.3 : 2.0)) {
                    if (now - s->due > s->interval && now >= s->late_due) { s->late_due = now + 60000; overruns++; }
                    continue;
                }
                if (!best || s->due < best->due) best = s;
            }
            if (!best) break;
            for (int k = 0; k < best->nsec; k++) q_section(best->pid, best->sec[k].d, best->sec[k].len);
            best->due += best->interval;
            if (best->due < now) best->due = now + best->interval;
        }

        acc += (now - last) * pps / 1000.0;
        last = now;
        if (acc > pps) acc = pps;                                   /* never burst more than 1 s */
        while (acc >= 7) {
            for (int i = 0; i < 7; i++) {
                uint8_t *p = dgram + i * 188;
                /* hi first, but every 4th packet is offered to lo so it is never starved */
                int lo_turn = (++turn & 3) == 0;
                if ((lo_turn && q_pop(&q_lo, p)) || q_pop(&q_hi, p) || q_pop(&q_lo, p)) { }
                else { memset(p, 0xFF, 188); p[0] = 0x47; p[1] = 0x1F; p[2] = 0xFF; p[3] = 0x10; sent_null++; }
                sent_pkts++;
            }
            if (send(sock, dgram, sizeof dgram, 0) < 0 && errno != ECONNREFUSED && now >= warn_due) {
                logmsg("send: %s", strerror(errno)); warn_due = now + 10000;
            }
            acc -= 7;
        }
        usleep(4000);
    }
    state_save();
    logmsg("psipgen: stopped (%lu packets sent, %lu null)", sent_pkts, sent_null);
    return 0;
}

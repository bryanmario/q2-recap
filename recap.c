/* Recap (q2-recap): your listening, played back as a story, on the Shanling Q2 running Q2 Pod.
 *
 * Q2 Pod writes a line for every song you hear to its scrobble log on the card. Recap reads that
 * log, counts a time you pick (the last 7 days, 30 days, 3 months, or the year) and shows it as
 * nine screens: your minutes, top song, top songs, top artists, when you listen, top albums, new
 * finds and longest streak, and a summary. Each screen is also saved as a PNG beside the program.
 * Nothing leaves the Q2 and nothing but those pictures is written.
 *
 * One file, no libraries: raw MIPS o32 syscalls, a software renderer on /dev/fb0 (320 x 375,
 * 32 bpp, two pages; the 375 x 320 landscape view stored turned clockwise) and input as text
 * datagrams on INPUT_SOCK, as Q2 Pod's card games get them (q2-pod docs/internals.md):
 *   "k d CODE", "k u CODE"   a key down or up
 *   "w N"                    the wheel's raw travel, 200 a turn, rising anticlockwise
 *   "t d X Y", "t u X Y"     a touch down or up, in landscape view pixels
 * Built with -DHOST it draws every screen to PNG files instead (preview.sh). */

typedef unsigned u32;
typedef unsigned short u16;
typedef unsigned char u8;
typedef signed char s8;

#define W 375 /* the landscape view */
#define H 320
#define INPUT_SOCK "/tmp/q2-recap.input.sock"
#define KEY_RETURN 170
#define KEY_CENTER 218
#define WHEEL_STEP 28   /* the wheel's raw travel a step */
#define WHEEL_REST 250u /* ms: a pause this long starts a new turn */
#define DAY 86400u
#define CLOCK_SET 1577836800u /* 2020: a clock before it was never set */
#define LOG_MAX (24u << 20)   /* of each log file, its last 24 MB */
#define LAST_YEAR_DAYS 14     /* the year just ended stays this long into the new one */
#define SCREENS 10            /* nine and the end */
#define YO 10                 /* the drawings sat under a status bar; a full screen has none */

/* ---- what the machine gives (two versions at the end of the file) ---- */
static long p_open(const char *path, int write);
static long p_read(long fd, void *buf, unsigned long n);
static long p_write(long fd, const void *buf, unsigned long n);
static void p_close(long fd);
static long p_size(long fd);
static void p_seek(long fd, long at);
static void p_mkdir(const char *path);
static int p_rename(const char *from, const char *to);
static void *p_alloc(unsigned long n); /* zeroed, kept until the end */
static u32 p_now(void);
static const char *p_env(const char *name);

/* ---- small things ---- */
static unsigned slen(const char *s) {
    unsigned n = 0;
    while (s[n]) ++n;
    return n;
}
static u8 lower(u8 c) { return c >= 'A' && c <= 'Z' ? (u8)(c + 32) : c; }
static int seq_nocase(const char *a, const char *b) {
    while (*a && lower((u8)*a) == lower((u8)*b)) ++a, ++b;
    return lower((u8)*a) == lower((u8)*b);
}
static void copy(void *to, const void *from, unsigned long n) {
    u8 *d = to;
    const u8 *s = from;
    while (n--) *d++ = *s++;
}
/* FNV-1a with a separator after each string, as Q2 Pod's fnv() (patch/coverflow.c) */
static u32 fnv(u32 h, const char *s, int fold) {
    for (; s && *s; ++s) h = (h ^ (fold ? lower((u8)*s) : (u8)*s)) * 16777619u;
    return h * 16777619u;
}
#define FNV_SEED 2166136261u

/* printf's %s %.Ns %d %u %0Nu %x %0Nx %c and %%, cut to size */
static int fmt(char *out, unsigned size, const char *f, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, f);
    unsigned n = 0;
#define PUT(ch) \
    do { \
        if (n + 1 < size) out[n] = (char)(ch); \
        ++n; \
    } while (0)
    for (; *f; ++f) {
        if (*f != '%') {
            PUT(*f);
            continue;
        }
        int zero = 0, width = 0, prec = -1;
        ++f;
        if (*f == '0') zero = 1, ++f;
        while (*f >= '0' && *f <= '9') width = width * 10 + *f++ - '0';
        if (*f == '.')
            for (prec = 0, ++f; *f >= '0' && *f <= '9';) prec = prec * 10 + *f++ - '0';
        if (*f == 's') {
            const char *s = __builtin_va_arg(ap, const char *);
            for (int k = 0; s && s[k] && (prec < 0 || k < prec); ++k) PUT(s[k]);
        } else if (*f == 'd' || *f == 'u' || *f == 'x') {
            char d[12];
            int k = 0, neg = 0;
            u32 v, base = *f == 'x' ? 16 : 10;
            if (*f == 'd') {
                int i = __builtin_va_arg(ap, int);
                neg = i < 0, v = neg ? 0u - (u32)i : (u32)i;
            } else
                v = __builtin_va_arg(ap, u32);
            do d[k++] = "0123456789abcdef"[v % base], v /= base;
            while (v);
            if (neg) PUT('-');
            for (int p = k; p < width; ++p) PUT(zero ? '0' : ' ');
            while (k) PUT(d[--k]);
        } else if (*f == 'c')
            PUT(__builtin_va_arg(ap, int));
        else if (*f)
            PUT(*f);
        else
            break;
    }
#undef PUT
    if (size) out[n < size ? n : size - 1] = 0;
    __builtin_va_end(ap);
    return (int)n;
}
static void count_text(char *out, unsigned size, u32 n) { /* 12,345 */
    if (n >= 1000000)
        fmt(out, size, "%u,%03u,%03u", n / 1000000, n / 1000 % 1000, n % 1000);
    else if (n >= 1000)
        fmt(out, size, "%u,%03u", n / 1000, n % 1000);
    else
        fmt(out, size, "%u", n);
}

/* ---- the clock: local time from TZ, as Q2 Pod's player has it ---- */
static struct {
    const u8 *file; /* a TZif file's body */
    u32 timecnt, typecnt;
    int fixed; /* seconds east, when there is no file */
} tz;
static u32 be32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static const u8 *slurp(const char *path, u32 *n, u32 tail);
static void tz_init(void) {
    const char *name = p_env("TZ");
    char path[160];
    u32 n = 0;
    if (!name || !*name) return;
    if (*name == ':') ++name;
    fmt(path, sizeof path, "/usr/share/zoneinfo/%s", name);
    const u8 *f = *name != '<' ? slurp(path, &n, 0) : 0;
    if (f && n > 44 && f[0] == 'T' && f[1] == 'Z' && f[2] == 'i' && f[3] == 'f') {
        u32 timecnt = be32(f + 32), typecnt = be32(f + 36);
        if (typecnt && timecnt < 4000 && 44 + timecnt * 5 + typecnt * 6 <= n) {
            tz.file = f + 44, tz.timecnt = timecnt, tz.typecnt = typecnt;
            return;
        }
    }
    /* a POSIX rule: a name (letters, or <...>), then hours[:minutes] west of Greenwich */
    const char *p = name;
    if (*p == '<')
        while (*p && *p++ != '>') {}
    else
        while ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')) ++p;
    int sign = 1, hours = 0, minutes = 0;
    if (*p == '-') sign = -1, ++p;
    else if (*p == '+') ++p;
    while (*p >= '0' && *p <= '9') hours = hours * 10 + *p++ - '0';
    if (*p == ':')
        for (++p; *p >= '0' && *p <= '9';) minutes = minutes * 10 + *p++ - '0';
    if (hours <= 24 && minutes < 60) tz.fixed = -sign * (hours * 3600 + minutes * 60);
}
static int tz_off(u32 utc) {
    if (!tz.file) return tz.fixed;
    const u8 *types = tz.file + tz.timecnt * 5;
    int type = -1;
    u32 lo = 0, hi = tz.timecnt;
    while (lo < hi) { /* the last change at or before utc */
        u32 mid = (lo + hi) / 2;
        int at = (int)be32(tz.file + mid * 4);
        if (at >= 0 && (u32)at <= utc) lo = mid + 1;
        else if (at < 0) lo = mid + 1;
        else hi = mid;
    }
    if (lo) type = tz.file[tz.timecnt * 4 + lo - 1];
    if (type < 0 || (u32)type >= tz.typecnt) {
        type = 0;
        for (u32 k = 0; k < tz.typecnt; ++k)
            if (!types[k * 6 + 4]) {
                type = (int)k;
                break;
            }
    }
    return (int)be32(types + (u32)type * 6);
}
typedef struct {
    int year, mon, mday, hour, min, sec, wday, yday;
    u32 day; /* the local day's number */
} date_t;
static int days_from_civil(int y, int m, int d) {
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    int yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}
static void local(u32 utc, date_t *t) {
    u32 at = utc + (u32)tz_off(utc), days = at / DAY, rest = at % DAY;
    int z = (int)days + 719468, era = z / 146097, doe = z - era * 146097;
    int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int mp = (5 * doy + 2) / 153;
    t->mday = doy - (153 * mp + 2) / 5 + 1;
    t->mon = mp < 10 ? mp + 2 : mp - 10; /* 0 to 11 */
    t->year = yoe + era * 400 + (t->mon < 2);
    t->hour = (int)(rest / 3600), t->min = (int)(rest / 60 % 60), t->sec = (int)(rest % 60);
    t->wday = (int)((days + 4) % 7);
    t->yday = (int)days - days_from_civil(t->year, 1, 1);
    t->day = days;
}

/* ---- the log ---- */
typedef struct {
    const char *artist, *album, *title;
    u32 hash, artist_id, album_id;
    u16 secs;
} song_t;
typedef struct {
    const char *name;
    u32 hash;
} artist_t;
typedef struct {
    const char *artist, *name;
    u32 hash;
} album_t;
typedef struct {
    u32 when, song;
} listen_t;
#define NONE 0xffffffffu

static struct {
    song_t *song;
    artist_t *artist;
    album_t *album;
    listen_t *listen;
    u32 nsong, nartist, nalbum, nlisten, cap;
    u32 *song_tab, *artist_tab, *album_tab, tab_mask;
    /* a count's working rows */
    u32 *plays, *first, *aplays, *afirst, *abest, *lplays, *lbest;
    u32 now;
    const char *root;
} L;

/* path's bytes with a NUL after them, its last `tail` bytes when it is longer (0: all) */
static const u8 *slurp(const char *path, u32 *n, u32 tail) {
    long fd = p_open(path, 0);
    if (fd < 0) return 0;
    long size = p_size(fd);
    if (size <= 0) {
        p_close(fd);
        return 0;
    }
    u32 want = (u32)size, skip = 0;
    if (tail && want > tail) skip = want - tail, want = tail;
    u8 *buf = p_alloc(want + 2);
    u32 got = 0;
    if (buf) {
        p_seek(fd, (long)skip);
        for (long k; got < want && (k = p_read(fd, buf + got, want - got)) > 0;) got += (u32)k;
        buf[got] = 0;
    }
    p_close(fd);
    *n = got;
    return buf;
}
static u32 find_song(const char *artist, const char *title, u32 hash) {
    for (u32 k = hash & L.tab_mask;; k = (k + 1) & L.tab_mask) {
        u32 i = L.song_tab[k];
        if (!i) {
            L.song_tab[k] = L.nsong + 1;
            return NONE;
        }
        const song_t *s = &L.song[i - 1];
        if (s->hash == hash && seq_nocase(s->artist, artist) && seq_nocase(s->title, title)) return i - 1;
    }
}
static u32 artist_id(const char *name) {
    u32 hash = fnv(FNV_SEED, name, 1);
    for (u32 k = hash & L.tab_mask;; k = (k + 1) & L.tab_mask) {
        u32 i = L.artist_tab[k];
        if (!i) {
            L.artist[L.nartist].name = name, L.artist[L.nartist].hash = hash;
            L.artist_tab[k] = ++L.nartist;
            return L.nartist - 1;
        }
        if (L.artist[i - 1].hash == hash && seq_nocase(L.artist[i - 1].name, name)) return i - 1;
    }
}
static u32 album_id(const char *artist, const char *name) {
    if (!*name) return NONE;
    u32 hash = fnv(fnv(FNV_SEED, artist, 1), name, 1);
    for (u32 k = hash & L.tab_mask;; k = (k + 1) & L.tab_mask) {
        u32 i = L.album_tab[k];
        if (!i) {
            L.album[L.nalbum].artist = artist, L.album[L.nalbum].name = name, L.album[L.nalbum].hash = hash;
            L.album_tab[k] = ++L.nalbum;
            return L.nalbum - 1;
        }
        const album_t *a = &L.album[i - 1];
        if (a->hash == hash && seq_nocase(a->name, name) && seq_nocase(a->artist, artist)) return i - 1;
    }
}
/* One file's lines: artist, album, title, track number, seconds, L or S, start time, MusicBrainz
 * ID, between tabs (Rockbox's .scrobbler.log, which Q2 Pod writes). The buffer is cut up in place. */
static void parse(char *p) {
    while (*p) {
        char *f[8] = { 0 }, *line = p;
        int nf = 0;
        f[nf++] = p;
        for (; *p && *p != '\n'; ++p)
            if (*p == '\t') {
                *p = 0;
                if (nf < 8) f[nf++] = p + 1;
            } else if (*p == '\r')
                *p = 0;
        if (*p) *p++ = 0;
        if (*line == '#' || nf < 7 || f[5][0] != 'L' || !f[0][0] || !f[2][0]) continue;
        u32 when = 0, secs = 0;
        for (const char *d = f[6]; *d >= '0' && *d <= '9'; ++d) when = when * 10 + (u32)(*d - '0');
        for (const char *d = f[4]; *d >= '0' && *d <= '9' && secs < 100000; ++d) secs = secs * 10 + (u32)(*d - '0');
        if (when < CLOCK_SET || L.nlisten >= L.cap) continue;
        u32 hash = fnv(fnv(FNV_SEED, f[0], 1), f[2], 1), i = find_song(f[0], f[2], hash);
        if (i == NONE) {
            i = L.nsong++;
            L.song[i].artist = f[0], L.song[i].title = f[2], L.song[i].hash = hash;
            L.song[i].artist_id = artist_id(f[0]);
        }
        L.song[i].album = f[1], L.song[i].album_id = album_id(f[0], f[1]); /* the latest play's */
        L.song[i].secs = (u16)(secs > 0 && secs < 7200 ? secs : 210);      /* 3.5 minutes when unknown */
        L.listen[L.nlisten].when = when, L.listen[L.nlisten++].song = i;
    }
}
static void load_log(void) {
    static const char *const names[] = { "/.q2/data/scrobbler.log.sent", "/.scrobbler.log.sent", "/.q2/data/scrobbler.log",
                                         "/.scrobbler.log" };
    char *text[4] = { 0 };
    char path[200];
    u32 lines = 0;
    for (int k = 0; k < 4; ++k) {
        u32 n = 0;
        fmt(path, sizeof path, "%s%s", L.root, names[k]);
        text[k] = (char *)slurp(path, &n, LOG_MAX);
        if (!text[k]) continue;
        char *p = text[k];
        if (n == LOG_MAX) /* a cut file: from its first whole line */
            while (*p && *p++ != '\n') {}
        text[k] = p;
        for (; *p; ++p) lines += *p == '\n';
        ++lines;
    }
    if (!lines) return;
    u32 tab = 64;
    while (tab < 2 * lines) tab *= 2;
    L.cap = lines, L.tab_mask = tab - 1;
    L.song = p_alloc(lines * sizeof *L.song), L.artist = p_alloc(lines * sizeof *L.artist);
    L.album = p_alloc(lines * sizeof *L.album), L.listen = p_alloc(lines * sizeof *L.listen);
    L.song_tab = p_alloc(tab * 4), L.artist_tab = p_alloc(tab * 4), L.album_tab = p_alloc(tab * 4);
    if (!L.song || !L.artist || !L.album || !L.listen || !L.song_tab || !L.artist_tab || !L.album_tab) {
        L.cap = 0;
        return;
    }
    for (int k = 0; k < 4; ++k)
        if (text[k]) parse(text[k]);
    /* oldest first (the files are nearly so already) */
    for (u32 gap = L.nlisten / 2; gap; gap = gap == 2 ? 1 : gap * 5 / 11)
        for (u32 i = gap; i < L.nlisten; ++i) {
            listen_t x = L.listen[i];
            u32 j = i;
            for (; j >= gap && L.listen[j - gap].when > x.when; j -= gap) L.listen[j] = L.listen[j - gap];
            L.listen[j] = x;
        }
    /* a listen logged twice (a log's line both sent and kept): once */
    u32 kept = 0;
    for (u32 i = 0; i < L.nlisten; ++i)
        if (!kept || L.listen[i].when != L.listen[kept - 1].when || L.listen[i].song != L.listen[kept - 1].song)
            L.listen[kept++] = L.listen[i];
    L.nlisten = kept;
    L.plays = p_alloc((L.nsong + 1) * 4), L.first = p_alloc((L.nsong + 1) * 4);
    L.aplays = p_alloc((L.nartist + 1) * 4), L.afirst = p_alloc((L.nartist + 1) * 4), L.abest = p_alloc((L.nartist + 1) * 4);
    L.lplays = p_alloc((L.nalbum + 1) * 4), L.lbest = p_alloc((L.nalbum + 1) * 4);
    if (!L.plays || !L.first || !L.aplays || !L.afirst || !L.abest || !L.lplays || !L.lbest) {
        L.nlisten = 0;
        return;
    }
    for (u32 i = 0; i < L.nlisten; ++i) { /* each song's and artist's first play ever */
        u32 s = L.listen[i].song, a = L.song[s].artist_id;
        if (!L.first[s]) L.first[s] = L.listen[i].when;
        if (!L.afirst[a]) L.afirst[a] = L.listen[i].when;
    }
}

/* ---- the numbers ---- */
#define TOPS 25
static struct {
    int kind; /* 0 week, 1 month, 2 three months, 3 the year */
    u32 from, to;
    char top_label[20], title[28], under[28], end[32], mine[20], before[28], dir[40];
    u32 plays, minutes, prev_minutes, seconds;
    int have_prev;
    u32 bars[31], nbars, best;
    char bar_letters[31], best_text[48];
    u32 top[TOPS], top_plays[TOPS], ntop; /* the lists show five; the rest are for the backgrounds */
    char song_day[12];
    struct {
        u32 id, plays, song;
    } artist[5];
    u32 nartist;
    u32 part[4];
    int persona; /* 0 to 3 the part of the day, 4 none ahead */
    u32 album[3], nalbum;
    int knows_new; /* the log starts before the time counted */
    u32 new_artists, new_songs, songs, artists, streak;
    u32 new_song; /* the most played song first heard in this time, or NONE */
    char streak_month[12];
} R;

static const char *const months[] = { "January", "February", "March",     "April",   "May",      "June",
                                      "July",    "August",   "September", "October", "November", "December" };
static const char *const weekdays[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };

static u32 year_start(int year) { /* the local year's first second */
    u32 at = (u32)days_from_civil(year, 1, 1) * DAY;
    at -= (u32)tz_off(at);
    return (u32)days_from_civil(year, 1, 1) * DAY - (u32)tz_off(at);
}
static void window(int kind) {
    static const u32 days[] = { 7, 30, 91 };
    static const char *const label[] = { "Last 7 Days", "Last 30 Days", "Last 3 Months", "Recap" },
                             *const under[] = { "Your Week in Music", "Your Month in Music", "Your 3 Months in Music",
                                                "Your Year in Music" },
                             *const what[] = { "Week", "Month", "3 Months" },
                             *const before[] = { "the week before", "the month before", "the 3 months before" };
    date_t now, from;
    local(L.now, &now);
    int year = now.year;
    R.kind = kind, R.to = L.now;
    if (kind == 3) {
        R.from = year_start(year);
        if (now.yday < LAST_YEAR_DAYS) /* the year just ended, whole */
            R.to = R.from - 1, R.from = year_start(--year);
    } else
        R.from = L.now - days[kind] * DAY;
    local(R.from, &from);
    char a[16], z[16];
    fmt(a, sizeof a, "%.3s %d", months[from.mon], from.mday);
    fmt(z, sizeof z, "%.3s %d", months[now.mon], now.mday);
    fmt(R.top_label, sizeof R.top_label, "%s", label[kind]);
    fmt(R.under, sizeof R.under, "%s", under[kind]);
    if (kind == 3) {
        fmt(R.title, sizeof R.title, "%d", year);
        fmt(R.end, sizeof R.end, "That Was Your %d", year);
        fmt(R.mine, sizeof R.mine, "Your %d", year);
        fmt(R.before, sizeof R.before, "%d", year - 1);
        fmt(R.dir, sizeof R.dir, "%d", year);
    } else {
        if (from.mon == now.mon)
            fmt(R.title, sizeof R.title, "%s\xe2\x80\x93%d", a, now.mday);
        else
            fmt(R.title, sizeof R.title, "%s \xe2\x80\x93 %s", a, z);
        fmt(R.end, sizeof R.end, "That Was Your %s", what[kind]);
        fmt(R.mine, sizeof R.mine, "Your %s", what[kind]);
        fmt(R.before, sizeof R.before, "%s", before[kind]);
        fmt(R.dir, sizeof R.dir, "%s to %s", what[kind], z);
    }
}
/* the seconds heard in the window, for the list of times */
static u32 window_seconds(void) {
    u32 secs = 0;
    for (u32 j = 0; j < L.nlisten; ++j)
        if (L.listen[j].when >= R.from && L.listen[j].when <= R.to) secs += L.song[L.listen[j].song].secs;
    return secs;
}
static void zero(u32 *p, u32 n) {
    while (n--) *p++ = 0;
}
static void compute(void) {
    u32 span = R.to - R.from, secs = 0, prev = 0, day_tally[7] = { 0 }, run = 0, last_day = 0, run_month = 0;
    date_t t;
    R.plays = R.minutes = R.prev_minutes = R.ntop = R.nartist = R.nalbum = 0;
    R.have_prev = 0, R.streak = 0, R.new_artists = R.new_songs = R.songs = R.artists = 0;
    R.song_day[0] = R.streak_month[0] = R.best_text[0] = 0, R.new_song = NONE;
    zero(R.bars, 31), zero(R.part, 4);
    R.nbars = R.kind == 3 ? 12 : R.kind == 2 ? 13 : R.kind == 1 ? 30 : 7;
    R.knows_new = L.nlisten && L.listen[0].when < R.from;
    zero(L.plays, L.nsong), zero(L.aplays, L.nartist), zero(L.lplays, L.nalbum);
    for (u32 j = 0; j < L.nlisten; ++j) {
        u32 when = L.listen[j].when, i = L.listen[j].song, s = L.song[i].secs;
        if (when < R.from) {
            if (when + span >= R.from) prev += s, R.have_prev = 1;
            continue;
        }
        if (when > R.to) continue;
        ++L.plays[i], ++R.plays, secs += s;
        local(when, &t);
        R.part[t.hour >= 5 && t.hour < 12 ? 0 : t.hour >= 12 && t.hour < 17 ? 1 : t.hour >= 17 && t.hour < 21 ? 2 : 3] += 1;
        u32 bar = R.kind == 3 ? (u32)t.mon : (when - R.from) / (R.kind == 2 ? 7 * DAY : DAY);
        if (bar >= R.nbars) bar = R.nbars - 1;
        R.bars[bar] += s;
        run = t.day == last_day ? run : t.day == last_day + 1 ? run + 1 : 1;
        last_day = t.day;
        if (run > R.streak) R.streak = run, run_month = (u32)t.mon;
    }
    R.seconds = secs, R.minutes = secs / 60, R.prev_minutes = prev / 60;
    fmt(R.streak_month, sizeof R.streak_month, "%s", months[run_month % 12]);
    /* the bars' letters and the biggest */
    R.best = 0;
    for (u32 k = 1; k < R.nbars; ++k)
        if (R.bars[k] > R.bars[R.best]) R.best = k;
    for (int k = 0; k < 31; ++k) R.bar_letters[k] = 0;
    if (R.kind == 3) {
        copy(R.bar_letters, "JFMAMJJASOND", 12);
        fmt(R.best_text, sizeof R.best_text, "Your biggest month was %s", months[R.best]);
    } else {
        local(R.from + R.best * (R.kind == 2 ? 7 * DAY : DAY), &t);
        for (u32 k = 0; R.kind == 0 && k < 7; ++k) {
            date_t d;
            local(R.from + k * DAY, &d);
            R.bar_letters[k] = weekdays[d.wday][0];
        }
        if (R.kind == 0)
            fmt(R.best_text, sizeof R.best_text, "Your biggest day was %s", weekdays[t.wday]);
        else
            fmt(R.best_text, sizeof R.best_text, R.kind == 1 ? "Your biggest day was %.3s %d" : "Your biggest week began %.3s %d",
                months[t.mon], t.mday);
    }
    /* songs, their artists and albums */
    for (u32 i = 0; i < L.nsong; ++i) {
        u32 v = L.plays[i], a = L.song[i].artist_id, al = L.song[i].album_id;
        if (!v) continue;
        ++R.songs, R.new_songs += L.first[i] >= R.from;
        if (R.knows_new && L.first[i] >= R.from && (R.new_song == NONE || v > L.plays[R.new_song])) R.new_song = i;
        if (!L.aplays[a] || v > L.plays[L.abest[a]]) L.abest[a] = i;
        L.aplays[a] += v;
        if (al != NONE) {
            if (!L.lplays[al] || v > L.plays[L.lbest[al]]) L.lbest[al] = i;
            L.lplays[al] += v;
        }
    }
    for (u32 a = 0; a < L.nartist; ++a)
        if (L.aplays[a]) ++R.artists, R.new_artists += L.afirst[a] >= R.from;
    for (; R.ntop < TOPS; ++R.ntop) { /* the most played, an earlier one first among equals */
        u32 best = NONE;
        for (u32 i = 0; i < L.nsong; ++i) {
            if (!L.plays[i] || (best != NONE && L.plays[i] <= L.plays[best])) continue;
            u32 k = 0;
            while (k < R.ntop && R.top[k] != i) ++k;
            if (k == R.ntop) best = i;
        }
        if (best == NONE) break;
        R.top[R.ntop] = best, R.top_plays[R.ntop] = L.plays[best];
    }
    for (; R.nartist < 5; ++R.nartist) {
        u32 best = NONE;
        for (u32 a = 0; a < L.nartist; ++a) {
            if (!L.aplays[a] || (best != NONE && L.aplays[a] <= L.aplays[best])) continue;
            u32 k = 0;
            while (k < R.nartist && R.artist[k].id != a) ++k;
            if (k == R.nartist) best = a;
        }
        if (best == NONE) break;
        R.artist[R.nartist].id = best, R.artist[R.nartist].plays = L.aplays[best], R.artist[R.nartist].song = L.abest[best];
    }
    for (; R.nalbum < 3; ++R.nalbum) {
        u32 best = NONE;
        for (u32 a = 0; a < L.nalbum; ++a) {
            if (!L.lplays[a] || (best != NONE && L.lplays[a] <= L.lplays[best])) continue;
            u32 k = 0;
            while (k < R.nalbum && R.album[k] != a) ++k;
            if (k == R.nalbum) best = a;
        }
        if (best == NONE) break;
        R.album[R.nalbum] = best;
    }
    /* the top song's day of the week */
    for (u32 j = 0; R.ntop && j < L.nlisten; ++j) {
        if (L.listen[j].when < R.from || L.listen[j].when > R.to || L.listen[j].song != R.top[0]) continue;
        local(L.listen[j].when, &t);
        ++day_tally[t.wday];
    }
    u32 top_day = 0;
    for (u32 k = 1; k < 7; ++k)
        if (day_tally[k] > day_tally[top_day]) top_day = k;
    if (R.ntop && day_tally[top_day]) fmt(R.song_day, sizeof R.song_day, "%ss", weekdays[top_day]);
    /* when: a part of the day is ahead by 5 points of the plays, or none is */
    u32 lead = 0, second = 0;
    for (u32 k = 1; k < 4; ++k)
        if (R.part[k] > R.part[lead]) lead = k;
    for (u32 k = 0; k < 4; ++k)
        if (k != lead && R.part[k] > second) second = R.part[k];
    R.persona = R.plays && (R.part[lead] - second) * 100 >= 5 * R.plays ? (int)lead : 4;
}

/* ---- drawing ---- */
static u32 canvas_a[W * H], canvas_b[W * H], back[W * H];
static u32 *cv = canvas_a;

/* colour 0xAARRGGBB over the pixel, its alpha times cover of 255 */
static void blend(u32 *d, u32 c, u32 cover) {
    u32 a = (c >> 24) * cover / 255, s = *d, ia = 255 - a;
    if (a >= 255) {
        *d = c & 0xffffff;
        return;
    }
    if (!a) return;
    u32 r = ((c >> 16 & 255) * a + (s >> 16 & 255) * ia + 127) / 255, g = ((c >> 8 & 255) * a + (s >> 8 & 255) * ia + 127) / 255,
        b = ((c & 255) * a + (s & 255) * ia + 127) / 255;
    *d = r << 16 | g << 8 | b;
}
/* how much of pixel (x, y) lies in the circle of radius r about (cx, cy), all in pixels, of 255 */
static u32 disc_cover(int x, int y, int cx2, int cy2, int r) { /* the centre doubled, for half pixels */
    int in = 0;
    for (int sy = 0; sy < 4; ++sy)
        for (int sx = 0; sx < 4; ++sx) {
            int dx = 8 * x + 2 * sx + 1 - 4 * cx2, dy = 8 * y + 2 * sy + 1 - 4 * cy2; /* eighths */
            in += dx * dx + dy * dy <= 64 * r * r;
        }
    return (u32)in * 255 / 16;
}
static void box(int x, int y, int w, int h, u32 color, int radius) {
    if (2 * radius > w) radius = w / 2;
    if (2 * radius > h) radius = h / 2;
    for (int j = y < 0 ? 0 : y; j < y + h && j < H; ++j)
        for (int i = x < 0 ? 0 : x; i < x + w && i < W; ++i) {
            u32 cover = 255;
            int cx = i < x + radius ? x + radius : i >= x + w - radius ? x + w - radius : -1,
                cy = j < y + radius ? y + radius : j >= y + h - radius ? y + h - radius : -1;
            if (cx >= 0 && cy >= 0) cover = disc_cover(i, j, 2 * cx, 2 * cy, radius);
            if (cover) blend(&cv[j * W + i], color, cover);
        }
}
static void ring(int cx, int cy, int r_out, int r_in, u32 color) { /* a disc with a hole */
    for (int j = cy - r_out; j < cy + r_out; ++j)
        for (int i = cx - r_out; i < cx + r_out; ++i) {
            if (i < 0 || j < 0 || i >= W || j >= H) continue;
            u32 cover = disc_cover(i, j, 2 * cx, 2 * cy, r_out);
            if (r_in > 0) cover = cover * (255 - disc_cover(i, j, 2 * cx, 2 * cy, r_in)) / 255;
            if (cover) blend(&cv[j * W + i], color, cover);
        }
}

/* ---- letters: font.bin (tools/font.py) ---- */
typedef struct {
    u8 weight, px, ascent, line;
    u32 n, off;
} fset_t;
typedef struct {
    u16 cp;
    u8 adv, w, h;
    s8 left, top;
    u8 pad;
    u32 off;
} glyph_t;
extern const u8 font_blob[];
__asm__(".section .rodata\n.balign 4\n.globl font_blob\nfont_blob:\n.incbin \"font.bin\"\n.balign 4\n.text\n");
enum { BOLD, PLAIN };
enum { LEFT, CENTER, RIGHT };

static const fset_t *font_set(int weight, int px) {
    const fset_t *sets = (const fset_t *)(font_blob + 4), *best = sets;
    u32 n = *(const u32 *)font_blob;
    int miss = 1000;
    for (u32 k = 0; k < n; ++k) {
        int d = (sets[k].weight == weight ? 0 : 500) + (sets[k].px > px ? sets[k].px - px : px - sets[k].px);
        if (d < miss) miss = d, best = &sets[k];
    }
    return best;
}
static const glyph_t *font_glyph(const fset_t *f, u32 cp) {
    const glyph_t *g = (const glyph_t *)(font_blob + f->off);
    for (int pass = 0; pass < 2; ++pass, cp = '?') {
        u32 lo = 0, hi = f->n;
        while (lo < hi) {
            u32 mid = (lo + hi) / 2;
            if (g[mid].cp < cp) lo = mid + 1;
            else hi = mid;
        }
        if (lo < f->n && g[lo].cp == cp) return &g[lo];
    }
    return g;
}
/* the next character of UTF-8 text; bytes that are none read as '?' */
static u32 next_char(const char **s) {
    const u8 *p = (const u8 *)*s;
    u32 c = *p++, more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
    if (c >= 0x80 && !more) c = '?';
    else if (more) {
        c &= 0x3fu >> more;
        for (u32 k = 0; k < more; ++k) {
            if ((*p & 0xc0) != 0x80) {
                c = '?';
                break;
            }
            c = c << 6 | (*p++ & 0x3f);
        }
    }
    *s = (const char *)p;
    return c;
}
static int text_w(const char *s, int px, int weight) {
    const fset_t *f = font_set(weight, px);
    int w = 0;
    while (*s) w += font_glyph(f, next_char(&s))->adv;
    return w;
}
/* s on one line centred on height yc: from x, centred on x, or ending at x */
static void text(const char *s, int x, int yc, int px, u32 color, int align, int weight) {
    const fset_t *f = font_set(weight, px);
    int top = yc - f->line / 2;
    if (align != LEFT) x -= text_w(s, px, weight) * align / 2;
    while (*s) {
        const glyph_t *g = font_glyph(f, next_char(&s));
        const u8 *bits = font_blob + g->off;
        for (int j = 0; j < g->h; ++j) {
            int y = top + g->top + j;
            if (y < 0 || y >= H) continue;
            for (int i = 0; i < g->w; ++i) {
                int at = x + g->left + i;
                u32 a = bits[j * g->w + i];
                if (a && at >= 0 && at < W) blend(&cv[y * W + at], color, a);
            }
        }
        x += g->adv;
    }
}
/* s cut to fit w, with an ellipsis */
static const char *fit(char *out, unsigned size, const char *s, int px, int weight, int w) {
    fmt(out, size, "%s", s);
    unsigned n = slen(out);
    while (n > 1 && text_w(out, px, weight) > w) {
        do --n;
        while (n > 1 && ((u8)out[n] & 0xc0) == 0x80); /* whole characters */
        while (n > 1 && out[n - 1] == ' ') --n;
        if (n + 4 > size) continue;
        copy(out + n, "\xe2\x80\xa6", 4);
    }
    return out;
}

/* ---- JPEG: baseline only, as the covers in Q2 Pod's Cover Flow cache are ---- */
#define JMAX 640
static u8 jplane[3][JMAX * JMAX];
static struct {
    const u8 *p, *end;
    u32 bits;
    int nbits, w, h, nc, restart, bad;
    struct {
        int id, hs, vs, tq, td, ta, pred;
    } c[3];
    u8 qt[4][64];
    struct {
        u8 count[17], val[256];
        int min[17], max[17], ptr[17];
    } huff[2][4];
} J;
static const u8 zigzag[64] = { 0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
                               41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
                               30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63 };
static int jbit(void) {
    if (!J.nbits) {
        u32 b = 0;
        if (J.p < J.end) {
            b = *J.p++;
            if (b == 0xff) {
                if (J.p < J.end && *J.p == 0) ++J.p;
                else --J.p, b = 0; /* a marker: zeros until the caller meets it */
            }
        }
        J.bits = b, J.nbits = 8;
    }
    return (int)(J.bits >> --J.nbits & 1);
}
static int jreceive(int n) {
    int v = 0;
    for (int k = 0; k < n; ++k) v = v << 1 | jbit();
    return n && v < 1 << (n - 1) ? v - (1 << n) + 1 : v;
}
static int jdecode(int cls, int id) {
    int code = 0;
    for (int len = 1; len <= 16; ++len) {
        code = code << 1 | jbit();
        if (J.huff[cls][id].count[len] && code <= J.huff[cls][id].max[len])
            return J.huff[cls][id].val[J.huff[cls][id].ptr[len] + code - J.huff[cls][id].min[len]];
    }
    J.bad = 1;
    return 0;
}
#define W1 2841
#define W2 2676
#define W3 2408
#define W5 1609
#define W6 1108
#define W7 565
static void idct_row(int *b) {
    int x0, x1, x2, x3, x4, x5, x6, x7, x8;
    if (!((x1 = b[4] * 2048) | (x2 = b[6]) | (x3 = b[2]) | (x4 = b[1]) | (x5 = b[7]) | (x6 = b[5]) | (x7 = b[3]))) {
        b[0] = b[1] = b[2] = b[3] = b[4] = b[5] = b[6] = b[7] = b[0] * 8;
        return;
    }
    x0 = b[0] * 2048 + 128;
    x8 = W7 * (x4 + x5), x4 = x8 + (W1 - W7) * x4, x5 = x8 - (W1 + W7) * x5;
    x8 = W3 * (x6 + x7), x6 = x8 - (W3 - W5) * x6, x7 = x8 - (W3 + W5) * x7;
    x8 = x0 + x1, x0 -= x1;
    x1 = W6 * (x3 + x2), x2 = x1 - (W2 + W6) * x2, x3 = x1 + (W2 - W6) * x3;
    x1 = x4 + x6, x4 -= x6, x6 = x5 + x7, x5 -= x7;
    x7 = x8 + x3, x8 -= x3, x3 = x0 + x2, x0 -= x2;
    x2 = (181 * (x4 + x5) + 128) >> 8, x4 = (181 * (x4 - x5) + 128) >> 8;
    b[0] = (x7 + x1) >> 8, b[1] = (x3 + x2) >> 8, b[2] = (x0 + x4) >> 8, b[3] = (x8 + x6) >> 8;
    b[4] = (x8 - x6) >> 8, b[5] = (x0 - x4) >> 8, b[6] = (x3 - x2) >> 8, b[7] = (x7 - x1) >> 8;
}
static u8 clip(int v) { return (u8)(v < 0 ? 0 : v > 255 ? 255 : v); }
static void idct_col(const int *b, u8 *out, int stride) {
    int x0, x1, x2, x3, x4, x5, x6, x7, x8;
    if (!((x1 = b[32] * 256) | (x2 = b[48]) | (x3 = b[16]) | (x4 = b[8]) | (x5 = b[56]) | (x6 = b[40]) | (x7 = b[24]))) {
        u8 v = clip(((b[0] + 32) >> 6) + 128);
        for (int k = 0; k < 8; ++k, out += stride) *out = v;
        return;
    }
    x0 = b[0] * 256 + 8192;
    x8 = W7 * (x4 + x5) + 4, x4 = (x8 + (W1 - W7) * x4) >> 3, x5 = (x8 - (W1 + W7) * x5) >> 3;
    x8 = W3 * (x6 + x7) + 4, x6 = (x8 - (W3 - W5) * x6) >> 3, x7 = (x8 - (W3 + W5) * x7) >> 3;
    x8 = x0 + x1, x0 -= x1;
    x1 = W6 * (x3 + x2) + 4, x2 = (x1 - (W2 + W6) * x2) >> 3, x3 = (x1 + (W2 - W6) * x3) >> 3;
    x1 = x4 + x6, x4 -= x6, x6 = x5 + x7, x5 -= x7;
    x7 = x8 + x3, x8 -= x3, x3 = x0 + x2, x0 -= x2;
    x2 = (181 * (x4 + x5) + 128) >> 8, x4 = (181 * (x4 - x5) + 128) >> 8;
    int v[8] = { x7 + x1, x3 + x2, x0 + x4, x8 + x6, x8 - x6, x0 - x4, x3 - x2, x7 - x1 };
    for (int k = 0; k < 8; ++k, out += stride) *out = clip((v[k] >> 14) + 128);
}
static void jblock(int ci, u8 *out, int stride) {
    int b[64] = { 0 };
    int t = jdecode(0, J.c[ci].td);
    J.c[ci].pred += jreceive(t);
    b[0] = J.c[ci].pred * J.qt[J.c[ci].tq][0];
    for (int k = 1; k < 64 && !J.bad; ++k) {
        int rs = jdecode(1, J.c[ci].ta), run = rs >> 4, size = rs & 15;
        if (!size) {
            if (run != 15) break;
            k += 15;
            continue;
        }
        k += run;
        if (k > 63) {
            J.bad = 1;
            break;
        }
        b[zigzag[k]] = jreceive(size) * J.qt[J.c[ci].tq][k];
    }
    for (int k = 0; k < 64; k += 8) idct_row(b + k);
    for (int k = 0; k < 8; ++k) idct_col(b + k, out + k, stride);
}
/* the picture in jplane, J.w by J.h; 1 when decoded */
static int jpeg(const u8 *p, u32 n) {
    int hmax = 1, vmax = 1, seen = 0;
    J.p = p, J.end = p + n, J.nbits = 0, J.restart = 0, J.bad = 0, J.nc = 0;
    if (n < 4 || p[0] != 0xff || p[1] != 0xd8) return 0;
    for (J.p += 2; J.p + 4 <= J.end;) {
        if (*J.p != 0xff) return 0;
        int m = J.p[1];
        if (m == 0xff) {
            ++J.p;
            continue;
        }
        u32 len = (u32)J.p[2] << 8 | J.p[3];
        const u8 *s = J.p + 4, *e = J.p + 2 + len;
        if (len < 2 || e > J.end) return 0;
        if (m == 0xdb) /* quantisation tables, as the file orders them */
            while (s + 65 <= e) {
                if (*s >> 4 || (*s & 15) > 3) return 0;
                copy(J.qt[*s & 15], s + 1, 64), s += 65;
            }
        else if (m == 0xc4) /* Huffman tables */
            while (s + 17 <= e) {
                int cls = *s >> 4, id = *s & 15, total = 0, code = 0;
                if (cls > 1 || id > 3) return 0;
                J.huff[cls][id].count[0] = 0;
                for (int k = 1; k <= 16; ++k) {
                    J.huff[cls][id].count[k] = s[k];
                    J.huff[cls][id].ptr[k] = total, J.huff[cls][id].min[k] = code;
                    code += s[k], total += s[k];
                    J.huff[cls][id].max[k] = code - 1;
                    code <<= 1;
                }
                if (total > 256 || s + 17 + total > e) return 0;
                copy(J.huff[cls][id].val, s + 17, (u32)total), s += 17 + total;
            }
        else if (m == 0xc0 || m == 0xc1) { /* the frame */
            if (len < 8 || s[0] != 8) return 0;
            J.h = s[1] << 8 | s[2], J.w = s[3] << 8 | s[4], J.nc = s[5];
            if ((J.nc != 1 && J.nc != 3) || len < 8 + 3 * (u32)J.nc || !J.w || !J.h) return 0;
            for (int k = 0; k < J.nc; ++k) {
                J.c[k].id = s[6 + 3 * k], J.c[k].hs = s[7 + 3 * k] >> 4, J.c[k].vs = s[7 + 3 * k] & 15;
                J.c[k].tq = s[8 + 3 * k] & 3;
                if (J.c[k].hs < 1 || J.c[k].hs > 2 || J.c[k].vs < 1 || J.c[k].vs > 2) return 0;
                if (J.c[k].hs > hmax) hmax = J.c[k].hs;
                if (J.c[k].vs > vmax) vmax = J.c[k].vs;
            }
            seen = 1;
        } else if (m == 0xdd)
            J.restart = s[0] << 8 | s[1];
        else if (m == 0xc2 || (m >= 0xc5 && m <= 0xcf && m != 0xc8 && m != 0xcc))
            return 0; /* progressive and the rest: not read */
        else if (m == 0xda) { /* the scan */
            if (!seen || s[0] != J.nc || len < 6 + 2 * (u32)J.nc) return 0;
            for (int k = 0; k < J.nc; ++k) J.c[k].td = s[2 + 2 * k] >> 4 & 3, J.c[k].ta = s[2 + 2 * k] & 3;
            J.p = e;
            break;
        }
        J.p = e;
    }
    if (!seen) return 0;
    int mw = 8 * hmax, mh = 8 * vmax, mx = (J.w + mw - 1) / mw, my = (J.h + mh - 1) / mh;
    if (mx * mw > JMAX || my * mh > JMAX) return 0;
    for (int k = 0; k < 3; ++k) J.c[k].pred = 0;
    for (int y = 0, left = J.restart; y < my; ++y)
        for (int x = 0; x < mx; ++x) {
            if (J.restart && !left) { /* a restart marker: the bits start over */
                J.nbits = 0;
                while (J.p + 1 < J.end && !(J.p[0] == 0xff && J.p[1] >= 0xd0 && J.p[1] <= 0xd7)) ++J.p;
                J.p += 2;
                for (int k = 0; k < 3; ++k) J.c[k].pred = 0;
                left = J.restart;
            }
            --left;
            for (int k = 0; k < J.nc; ++k)
                for (int v = 0; v < J.c[k].vs; ++v)
                    for (int h = 0; h < J.c[k].hs; ++h)
                        jblock(k, jplane[k] + (y * J.c[k].vs + v) * 8 * JMAX + (x * J.c[k].hs + h) * 8, JMAX);
            if (J.bad) return 0;
        }
    for (int k = 0; k < J.nc; ++k) J.c[k].hs = hmax / J.c[k].hs, J.c[k].vs = vmax / J.c[k].vs; /* now its step */
    return 1;
}
static void jpixel(int x, int y, int *rgb) {
    int Y = jplane[0][y * JMAX + x];
    if (J.nc == 1) {
        rgb[0] = rgb[1] = rgb[2] = Y;
        return;
    }
    int cb = jplane[1][(y / J.c[1].vs) * JMAX + x / J.c[1].hs] - 128, cr = jplane[2][(y / J.c[2].vs) * JMAX + x / J.c[2].hs] - 128;
    rgb[0] = clip(Y + ((359 * cr) >> 8)), rgb[1] = clip(Y - ((88 * cb + 183 * cr) >> 8)), rgb[2] = clip(Y + ((454 * cb) >> 8));
}

/* ---- covers: Q2 Pod's Cover Flow cache, by the artist and album as it keys them ---- */
#define COVER_PX 160
#define COVERS 12
static struct {
    u32 key, used;
    int side; /* 0: none to show */
    u8 rgb[COVER_PX * COVER_PX * 3];
} covers[COVERS];
static u32 cover_clock;
static int cover(const char *artist, const char *album) { /* its slot */
    u32 key = fnv(fnv(FNV_SEED, artist, 0), album, 0) | 1, n = 0;
    int slot = 0;
    for (int k = 0; k < COVERS; ++k) {
        if (covers[k].key == key) {
            covers[k].used = ++cover_clock;
            return k;
        }
        if (covers[k].used < covers[slot].used) slot = k;
    }
    covers[slot].key = key, covers[slot].used = ++cover_clock, covers[slot].side = 0;
    static u8 file[512 << 10]; /* a cached cover is 160 px: a few tens of KB */
    char path[200];
    fmt(path, sizeof path, "%s/.coverflow/%08x.jpg", L.root, fnv(fnv(FNV_SEED, artist, 0), album, 0));
    long fd = *album ? p_open(path, 0) : -1;
    if (fd < 0) return slot;
    for (long k; n < sizeof file && (k = p_read(fd, file + n, sizeof file - n)) > 0;) n += (u32)k;
    p_close(fd);
    if (n == sizeof file || !jpeg(file, n)) return slot;
    int side = J.w < J.h ? J.w : J.h, out = side < COVER_PX ? side : COVER_PX, x0 = (J.w - side) / 2, y0 = (J.h - side) / 2;
    for (int y = 0; y < out; ++y)
        for (int x = 0; x < out; ++x) { /* the middle square, each pixel its patch's average */
            int ax = x0 + x * side / out, bx = x0 + (x + 1) * side / out, ay = y0 + y * side / out, by = y0 + (y + 1) * side / out;
            int sum[3] = { 0, 0, 0 }, count = 0, rgb[3];
            for (int j = ay; j < by || j == ay; ++j)
                for (int i = ax; i < bx || i == ax; ++i) jpixel(i, j, rgb), sum[0] += rgb[0], sum[1] += rgb[1], sum[2] += rgb[2], ++count;
            for (int c = 0; c < 3; ++c) covers[slot].rgb[(y * out + x) * 3 + c] = (u8)(sum[c] / count);
        }
    covers[slot].side = out;
    return slot;
}
/* A song with no cover to show: a tile in one of six colours, by its album, with a record on it. */
static void tile(int x, int y, int side, u32 key) {
    static const u32 top[] = { 0x7c88ff, 0x4fd47a, 0xff5f86, 0xffb03a, 0xc878f5, 0x3cc2e6 },
                     bottom[] = { 0x4450d8, 0x1f9a45, 0xd81f4c, 0xe07a00, 0x9238cf, 0x0b84ab };
    u32 a = top[key % 6], b = bottom[key % 6];
    for (int j = 0; j < side; ++j) {
        u32 t = (u32)j * 255 / (u32)(side > 1 ? side - 1 : 1);
        u32 c = 0xff000000u | (((a >> 16 & 255) * (255 - t) + (b >> 16 & 255) * t) / 255) << 16 |
                (((a >> 8 & 255) * (255 - t) + (b >> 8 & 255) * t) / 255) << 8 | ((a & 255) * (255 - t) + (b & 255) * t) / 255;
        for (int i = 0; i < side; ++i)
            if (x + i >= 0 && x + i < W && y + j >= 0 && y + j < H) cv[(y + j) * W + x + i] = c & 0xffffff;
    }
    int cx = x + side / 2, cy = y + side / 2, r = side * 3 / 10;
    ring(cx, cy, r, 0, 0x38ffffffu);
    ring(cx, cy, r * 2 / 5, 0, 0x60ffffffu);
    ring(cx, cy, r / 7 > 1 ? r / 7 : 1, 0, 0x90000000u);
}
static void draw_cover(const char *artist, const char *album, int x, int y, int side) {
    int k = cover(artist, album), from = covers[k].side;
    box(x - 1, y - 1, side + 2, side + 2, 0x50000000u, 0);
    if (!from) {
        tile(x, y, side, fnv(fnv(FNV_SEED, artist, 1), album, 1));
        return;
    }
    const u8 *src = covers[k].rgb;
    for (int j = 0; j < side; ++j)
        for (int i = 0; i < side; ++i) {
            if (x + i < 0 || x + i >= W || y + j < 0 || y + j >= H) continue;
            int ax = i * from / side, bx = (i + 1) * from / side, ay = j * from / side, by = (j + 1) * from / side;
            u32 sum[3] = { 0, 0, 0 }, count = 0;
            for (int v = ay; v < by || v == ay; ++v)
                for (int u = ax; u < bx || u == ax; ++u) {
                    const u8 *p = src + (v * from + u) * 3;
                    sum[0] += p[0], sum[1] += p[1], sum[2] += p[2], ++count;
                }
            cv[(y + j) * W + x + i] = sum[0] / count << 16 | sum[1] / count << 8 | sum[2] / count;
        }
}
static void song_cover(u32 song, int x, int y, int side) { draw_cover(L.song[song].artist, L.song[song].album, x, y, side); }

/* The picture behind a screen: a song's cover onto a grid of 8 px cells, smoothed twice (make_grid),
 * then drawn back between the cells and dimmed (paint_back). With no cover, a slope of the tile's
 * colour. */
#define GW 47
#define GH 40
#define DIM 112 /* of 256 */
typedef u16 grid_t[GH][GW][3];
static void make_grid(grid_t g, u32 song) {
    static grid_t t;
    static const u32 hue[] = { 0x4450d8, 0x1f9a45, 0xd81f4c, 0xe07a00, 0x9238cf, 0x0b84ab };
    int k = song != NONE ? cover(L.song[song].artist, L.song[song].album) : -1, side = k >= 0 ? covers[k].side : 0;
    u32 key = song != NONE ? fnv(fnv(FNV_SEED, L.song[song].artist, 1), L.song[song].album, 1) : 4, c = hue[key % 6];
    for (int j = 0; j < GH; ++j)
        for (int i = 0; i < GW; ++i) {
            if (side) { /* the cover, 495 px across, behind the screen's middle */
                int u = (i * 8 + 4 + 60) * side / 495, v = (j * 8 + 4 + 87) * side / 495;
                const u8 *p = covers[k].rgb + ((v < side ? v : side - 1) * side + (u < side ? u : side - 1)) * 3;
                g[j][i][0] = p[0], g[j][i][1] = p[1], g[j][i][2] = p[2];
            } else { /* lit from the top left, dark at the bottom right */
                u32 lit = 150 - (u32)(i * 60 / GW) - (u32)(j * 70 / GH);
                g[j][i][0] = (u16)((c >> 16 & 255) * lit / 255), g[j][i][1] = (u16)((c >> 8 & 255) * lit / 255);
                g[j][i][2] = (u16)((c & 255) * lit / 255);
            }
        }
    for (int pass = 0; pass < 2; ++pass) {
        for (int j = 0; j < GH; ++j)
            for (int i = 0; i < GW; ++i)
                for (int ch = 0; ch < 3; ++ch) {
                    u32 sum = 0, n = 0;
                    for (int y = j - 1; y <= j + 1; ++y)
                        for (int x = i - 1; x <= i + 1; ++x)
                            if (y >= 0 && y < GH && x >= 0 && x < GW) sum += g[y][x][ch], ++n;
                    t[j][i][ch] = (u16)(sum / n);
                }
        copy(g, t, sizeof t);
    }
}
static void paint_back(grid_t g) {
    for (int y = 0; y < H; ++y) {
        int gy = y * 32 - 128, j = gy < 0 ? 0 : gy >> 8, fy = gy < 0 ? 0 : gy & 255, j1 = j + 1 < GH ? j + 1 : GH - 1;
        if (j >= GH) j = j1 = GH - 1;
        for (int x = 0; x < W; ++x) {
            int gx = x * 32 - 128, i = gx < 0 ? 0 : gx >> 8, fx = gx < 0 ? 0 : gx & 255, i1 = i + 1 < GW ? i + 1 : GW - 1;
            if (i >= GW) i = i1 = GW - 1;
            u32 px = 0;
            for (int ch = 0; ch < 3; ++ch) {
                int up = g[j][i][ch] * (256 - fx) + g[j][i1][ch] * fx, down = g[j1][i][ch] * (256 - fx) + g[j1][i1][ch] * fx;
                u32 q = (u32)(((up * (256 - fy) + down * fy) >> 16) * DIM) >> 8;
                px |= (q > 255 ? 255 : q) << (16 - 8 * ch);
            }
            back[y * W + x] = px;
        }
    }
}
/* Whose cover is behind each screen. A screen that shows a cover has that one behind it: the top
 * song's, the summary's and the end's the #1 song, the artists' the #1 artist's top song, the
 * albums' the #1 album; the new finds' is the most played of them. The others (the start, the
 * minutes, the top songs, when you listen) take the next most played songs whose albums no other
 * screen has yet, so the colours change as you go. */
static struct {
    u32 song[SCREENS];
    char made[SCREENS];
    grid_t grid[SCREENS];
    int on; /* the screen painted in back, or -1 */
} B;
static u32 album_of(u32 song) { return L.song[song].album_id != NONE ? L.song[song].album_id : 0x80000000u | song; }
static void plan_backs(void) {
    static const int others[] = { 0, 1, 3, 5, 7 };
    u32 used[SCREENS], nused = 0, next = 1;
    for (int k = 0; k < SCREENS; ++k) B.song[k] = NONE, B.made[k] = 0;
    B.on = -1;
    if (!R.ntop) return;
    B.song[2] = B.song[8] = B.song[9] = R.top[0];
    B.song[4] = R.nartist ? R.artist[0].song : R.top[0];
    B.song[6] = R.nalbum ? L.lbest[R.album[0]] : R.top[0];
    B.song[7] = R.new_song;
    for (int k = 0; k < SCREENS; ++k)
        if (B.song[k] != NONE) used[nused++] = album_of(B.song[k]);
    for (u32 o = 0; o < sizeof others / sizeof *others; ++o) {
        int k = others[o];
        if (B.song[k] != NONE) continue;
        B.song[k] = R.top[0]; /* too few albums in this time: the top song's again */
        while (next < R.ntop) {
            u32 song = R.top[next++], seen = 0;
            for (u32 u = 0; u < nused; ++u) seen |= used[u] == album_of(song);
            if (seen) continue;
            B.song[k] = song, used[nused++] = album_of(song);
            break;
        }
    }
}
/* back for this screen: its grid is made the first time, and painted when another's was there */
static void screen_back(int k) {
    if (B.on == k) return;
    if (B.on >= 0 && B.song[B.on] == B.song[k]) {
        B.on = k;
        return;
    }
    int from = 0;
    while (from < SCREENS && !(B.made[from] && B.song[from] == B.song[k])) ++from;
    if (from == SCREENS) from = k, make_grid(B.grid[k], B.song[k]), B.made[k] = 1;
    paint_back(B.grid[from]);
    B.on = k;
}
static void plain_back(void) { /* the list of times, and nothing to show */
    static grid_t g;
    make_grid(g, NONE);
    paint_back(g);
    B.on = -1;
}

/* ---- the screens: the drawings' own numbers ---- */
#define SOFT 0xffe1e6eeu
#define WHITE 0xffffffffu
#define X0 28
#define X1 347
#define MID 187
static void glass(int x0, int y0, int x1, int y1, int radius) {
    box(x0, y0, x1 - x0, y1 - y0, 0x46ffffffu, radius);
    box(x0 + 1, y0 + 1, x1 - x0 - 2, y1 - y0 - 2, 0x78000000u, radius - 1);
}
static void label(const char *s, int y) { text(s, MID, y - YO, 14, SOFT, CENTER, BOLD); }
static void sub(const char *s, int y) { text(s, MID, y - YO, 15, SOFT, CENTER, PLAIN); }
static void pill(const char *s, int y) {
    int half = text_w(s, 15, PLAIN) / 2 + 22;
    if (half < 118) half = 118;
    if (half > 170) half = 170;
    glass(MID - half, y - YO, MID + half, y - YO + 36, 18);
    text(s, MID, y - YO + 18, 15, WHITE, CENTER, PLAIN);
}
static void line(int x, int y, int w) { box(x, y - YO, w, 1, 0x3cffffffu, 0); }
static void plays_text(char *out, unsigned size, u32 n) { fmt(out, size, n == 1 ? "1 play" : "%u plays", n); }

static void open_screen(void) {
    unsigned n = slen(R.title);
    label(R.top_label, 64);
    text(R.title, MID, 122 - YO, n < 6 ? 76 : n < 12 ? 50 : 38, WHITE, CENTER, PLAIN);
    text(R.under, MID, 176 - YO, 20, WHITE, CENTER, BOLD);
    pill("Press Center to Start", 228);
}
static void time_screen(void) {
    char n[24], s[72];
    const char *unit = R.minutes == 1 ? "minute" : "minutes";
    label("You Listened For", 46);
    count_text(n, sizeof n, R.minutes);
    text(n, MID, 82 - YO, 50, WHITE, CENTER, PLAIN);
    if (!R.have_prev || !R.prev_minutes)
        fmt(s, sizeof s, "%s \xc2\xb7 your first Recap", unit);
    else {
        u32 a = R.minutes, p = R.prev_minutes, pct = (a > p ? a - p : p - a) * 100 / p;
        if (pct >= 1000) /* next to nothing before: no number worth saying */
            fmt(s, sizeof s, "%s \xc2\xb7 far more than %s", unit, R.before);
        else if (pct <= 2)
            fmt(s, sizeof s, "%s \xc2\xb7 about the same as %s", unit, R.before);
        else
            fmt(s, sizeof s, "%s \xc2\xb7 %s %u%% from %s", unit, a > p ? "up" : "down", pct, R.before);
    }
    sub(s, 120);
    u32 most = R.bars[R.best] ? R.bars[R.best] : 1;
    int bw = R.nbars <= 13 ? 16 : 6, base = 250 - YO;
    for (u32 k = 0; k < R.nbars; ++k) {
        int x = X0 + (int)k * (X1 - X0 - bw) / (int)(R.nbars - 1), h = (int)(R.bars[k] / 60 * 96 / (most / 60 ? most / 60 : 1));
        if (h < 3) h = 3;
        if (h > 96) h = 96;
        box(x, base - h, bw, h, k == R.best ? WHITE : 0x6effffffu, bw >= 8 ? 3 : 0);
        if (R.bar_letters[k]) {
            char one[2] = { R.bar_letters[k], 0 };
            text(one, x + bw / 2, base + 13, 11, k == R.best ? WHITE : SOFT, CENTER, PLAIN);
        }
    }
    text(R.best_text, MID, 282 - YO, 14, WHITE, CENTER, BOLD);
}
static void song_screen(void) {
    char f[200], s[64];
    label("Your Top Song", 46);
    if (!R.ntop) return;
    const song_t *t = &L.song[R.top[0]];
    song_cover(R.top[0], MID - 58, 62 - YO, 116);
    text(fit(f, sizeof f, t->title, 22, BOLD, 330), MID, 202 - YO, 22, WHITE, CENTER, BOLD);
    text(fit(f, sizeof f, t->artist, 15, PLAIN, 330), MID, 225 - YO, 15, SOFT, CENTER, PLAIN);
    if (R.song_day[0] && R.top_plays[0] > 1)
        fmt(s, sizeof s, "%u plays \xc2\xb7 most on %s", R.top_plays[0], R.song_day);
    else
        plays_text(s, sizeof s, R.top_plays[0]);
    pill(s, 248);
}
static void songs_screen(void) {
    char f[200], n[16];
    int y0 = 62, rows = R.ntop < 5 ? (int)R.ntop : 5;
    label("Your Top Songs", 46);
    glass(X0, y0 - YO, X1, 288 - YO, 12);
    for (int i = 0; i < rows; ++i) {
        int y = y0 + (288 - y0) * (2 * i + 1) / 10 - YO;
        const song_t *t = &L.song[R.top[i]];
        if (i) line(X0 + 18, y0 + (288 - y0) * i / 5, X1 - X0 - 36);
        fmt(n, sizeof n, "%d", i + 1);
        text(n, X0 + 18, y, 14, SOFT, LEFT, BOLD);
        song_cover(R.top[i], X0 + 36, y - 16, 32);
        plays_text(n, sizeof n, R.top_plays[i]);
        int room = X1 - 18 - text_w(n, 13, PLAIN) - 10 - (X0 + 78);
        text(fit(f, sizeof f, t->title, 15, BOLD, room), X0 + 78, y - 9, 15, WHITE, LEFT, BOLD);
        text(fit(f, sizeof f, t->artist, 13, PLAIN, room), X0 + 78, y + 9, 13, SOFT, LEFT, PLAIN);
        text(n, X1 - 18, y, 13, SOFT, RIGHT, PLAIN);
    }
}
static void artists_screen(void) {
    char f[200], n[32];
    label("Your Top Artists", 46);
    if (!R.nartist) return;
    song_cover(R.artist[0].song, X0, 62 - YO, 62);
    text(fit(f, sizeof f, L.artist[R.artist[0].id].name, 20, BOLD, 240), X0 + 76, 78 - YO, 20, WHITE, LEFT, BOLD);
    fmt(n, sizeof n, R.artist[0].plays == 1 ? "1 play \xc2\xb7 your #1" : "%u plays \xc2\xb7 your #1", R.artist[0].plays);
    text(n, X0 + 76, 102 - YO, 13, SOFT, LEFT, PLAIN);
    if (R.nartist < 2) return;
    glass(X0, 134 - YO, X1, 288 - YO, 12);
    for (u32 i = 1; i < R.nartist; ++i) {
        int y = 134 + 154 * (2 * (int)i - 1) / 8 - YO;
        if (i > 1) line(X0 + 18, 134 + 154 * ((int)i - 1) / 4, X1 - X0 - 36);
        fmt(n, sizeof n, "%u", i + 1);
        text(n, X0 + 18, y, 14, SOFT, LEFT, BOLD);
        text(fit(f, sizeof f, L.artist[R.artist[i].id].name, 16, BOLD, 175), X0 + 38, y, 16, WHITE, LEFT, BOLD);
        plays_text(n, sizeof n, R.artist[i].plays);
        text(n, X1 - 18, y, 13, SOFT, RIGHT, PLAIN);
    }
}
static void clock_screen(void) {
    static const char *const an[] = { "You\xe2\x80\x99re an", "You\xe2\x80\x99re a", "You\xe2\x80\x99re a", "You\xe2\x80\x99re a",
                                      "You\xe2\x80\x99re a" },
                             *const who[] = { "Early Bird", "Midday Hawk", "Sunset Dove", "Night Owl", "Free Bird" },
                             *const says[] = { "You listen most before noon.", "You listen most from noon to 5 PM.",
                                               "You listen most from 5 PM to 9 PM.", "You listen most after 9 PM.",
                                               "You listen about the same all day." },
                             *const part[] = { "Morning", "Afternoon", "Evening", "Night" };
    char n[8];
    u32 all = R.plays ? R.plays : 1, most = 1;
    for (int k = 0; k < 4; ++k)
        if (R.part[k] * 100 / all > most) most = R.part[k] * 100 / all;
    label(an[R.persona], 46);
    text(who[R.persona], MID, 82 - YO, 34, WHITE, CENTER, BOLD);
    sub(says[R.persona], 114);
    for (int k = 0; k < 4; ++k) {
        int y = 152 + 36 * k - YO, pct = (int)(R.part[k] * 100 / all), on = k == R.persona;
        int len = 152 * pct / (int)(most > 40 ? most : 40);
        text(part[k], X0 + 8, y, 15, WHITE, LEFT, BOLD);
        box(138, y - 5, 152, 10, 0x2dffffffu, 5);
        if (len >= 10) box(138, y - 5, len, 10, on ? WHITE : 0x78ffffffu, 5);
        fmt(n, sizeof n, "%d%%", pct);
        text(n, X1 - 8, y, 13, on ? WHITE : SOFT, RIGHT, PLAIN);
    }
}
static void albums_screen(void) {
    char f[200];
    int top = 76, side = 88, gap = (X1 - X0 - 3 * side) / 2, n = (int)R.nalbum, x0 = MID - (n * side + (n - 1) * gap) / 2;
    label("Your Top Albums", 46);
    if (!n) {
        sub("No album names in this time.", 150);
        return;
    }
    if (n == 1) { /* one: larger, in the middle */
        const album_t *a = &L.album[R.album[0]];
        draw_cover(a->artist, a->name, MID - 58, 70 - YO, 116);
        text(fit(f, sizeof f, a->name, 20, BOLD, 330), MID, 212 - YO, 20, WHITE, CENTER, BOLD);
        text(fit(f, sizeof f, a->artist, 15, PLAIN, 330), MID, 236 - YO, 15, SOFT, CENTER, PLAIN);
        return;
    }
    for (int i = 0; i < n; ++i) {
        const album_t *a = &L.album[R.album[i]];
        int x = x0 + i * (side + gap);
        char num[4];
        draw_cover(a->artist, a->name, x, top + 22 - YO, side);
        fmt(num, sizeof num, "%d", i + 1);
        text(num, x, top + 6 - YO, 14, SOFT, LEFT, BOLD);
        text(fit(f, sizeof f, a->name, 13, BOLD, side), x, top + 22 + side + 16 - YO, 13, WHITE, LEFT, BOLD);
        text(fit(f, sizeof f, a->artist, 12, PLAIN, side), x, top + 22 + side + 34 - YO, 12, SOFT, LEFT, PLAIN);
    }
}
static void new_screen(void) {
    char n[24], hero[48], s[72];
    if (R.knows_new) {
        label("You Found", 60);
        fmt(hero, sizeof hero, R.new_artists == 1 ? "1 new artist" : "%u new artists", R.new_artists);
        count_text(n, sizeof n, R.new_songs);
        fmt(s, sizeof s, R.new_songs == 1 ? "and 1 song you\xe2\x80\x99""d never played" : "and %s songs you\xe2\x80\x99""d never played", n);
    } else {
        label("You Played", 60);
        count_text(n, sizeof n, R.songs);
        fmt(hero, sizeof hero, R.songs == 1 ? "1 song" : "%s songs", n);
        fmt(s, sizeof s, R.artists == 1 ? "by 1 artist" : "by %u artists", R.artists);
    }
    text(hero, MID, 98 - YO, 32, WHITE, CENTER, BOLD);
    sub(s, 132);
    line(88, 164, 199);
    label("Your Longest Streak", 188);
    fmt(hero, sizeof hero, R.streak == 1 ? "1 day" : "%u days", R.streak);
    text(hero, MID, 226 - YO, 32, WHITE, CENTER, BOLD);
    if (R.streak < 2)
        fmt(s, sizeof s, "Play two days in a row to start one.");
    else if (R.kind == 0)
        fmt(s, sizeof s, "of music in a row");
    else
        fmt(s, sizeof s, "of music in a row, in %s", R.streak_month);
    sub(s, 260);
}
static void summary_screen(void) {
    char n[24], f[200];
    int tx = X0 + 96, c2 = 195;
    if (R.ntop) song_cover(R.top[0], X0, 40 - YO, 82);
    text(R.mine, tx, 52 - YO, 14, SOFT, LEFT, BOLD);
    count_text(n, sizeof n, R.minutes);
    text(n, tx, 80 - YO, 30, WHITE, LEFT, BOLD);
    text(R.minutes == 1 ? "minute listened" : "minutes listened", tx, 107 - YO, 12, SOFT, LEFT, PLAIN);
    glass(X0, 134 - YO, X1, 288 - YO, 12);
    text("Top Artists", X0 + 18, 154 - YO, 14, SOFT, LEFT, BOLD);
    text("Top Songs", c2, 154 - YO, 14, SOFT, LEFT, BOLD);
    for (int i = 0; i < 5; ++i) {
        int y = 178 + 23 * i - YO;
        fmt(n, sizeof n, "%d", i + 1);
        if (i < (int)R.nartist) {
            text(n, X0 + 18, y, 13, SOFT, LEFT, PLAIN);
            text(fit(f, sizeof f, L.artist[R.artist[i].id].name, 14, BOLD, c2 - 10 - (X0 + 34)), X0 + 34, y, 14, WHITE, LEFT, BOLD);
        }
        if (i < (int)R.ntop) {
            text(n, c2, y, 13, SOFT, LEFT, PLAIN);
            text(fit(f, sizeof f, L.song[R.top[i]].title, 14, BOLD, X1 - 18 - (c2 + 16)), c2 + 16, y, 14, WHITE, LEFT, BOLD);
        }
    }
}

/* ---- what is on screen ---- */
enum { EMPTY, PICK, SHOW };
static struct {
    int mode, sel, screen, end_sel, dirty, quit;
    int wheel;
    u32 wheel_ms;
    int touch_x, touch_y, touching; /* where the finger went down, for a swipe */
    int save_at, saved, save_failed; /* the screens' pictures */
    u32 seconds[4];                  /* each time's listening, for the list */
    char title[4][28];
    const char *app_dir;
} U;
static const char *const end_rows[] = { "Watch Again", "Pick Another Time", "Close" };
#define END_ROWS 3

static void end_screen(void) {
    text(R.end, MID, 58 - YO, 20, WHITE, CENTER, BOLD);
    sub(U.save_failed ? "The screens could not be saved on your card."
        : U.saved     ? "All 9 screens are saved on your card."
                      : "Saving the screens on your card\xe2\x80\xa6",
        84);
    for (int i = 0; i < END_ROWS; ++i) {
        int y = 112 + 54 * i - YO;
        if (i == U.end_sel)
            box(X0, y, X1 - X0, 44, 0xf0ffffffu, 12);
        else
            glass(X0, y, X1, y + 44, 12);
        text(end_rows[i], X0 + 18, y + 22, 17, i == U.end_sel ? 0xff16181cu : WHITE, LEFT, BOLD);
    }
}
static void draw_show(int screen) {
    static void (*const draw[SCREENS])(void) = { open_screen, time_screen,   song_screen, songs_screen,   artists_screen,
                                                 clock_screen, albums_screen, new_screen,  summary_screen, end_screen };
    screen_back(screen);
    copy(cv, back, sizeof back);
    draw[screen]();
    for (int k = 0; k < SCREENS; ++k) /* where you are */
        ring(MID - (SCREENS - 1) * 6 + k * 12, 304 - YO, 3, 0, k == screen ? WHITE : 0x78ffffffu);
}
static void draw_pick(void) {
    static const char *const names[] = { "Last 7 Days", "Last 30 Days", "Last 3 Months" };
    char detail[96], h[16];
    copy(cv, back, sizeof back);
    text("Recap", MID, 30, 20, WHITE, CENTER, BOLD);
    for (int k = 0; k < 4; ++k) {
        int y = 54 + 62 * k, on = k == U.sel;
        u32 secs = U.seconds[k], hours = (secs + 1800) / 3600;
        const char *unit = secs < 3600 ? (secs / 60 == 1 ? "minute" : "minutes") : hours == 1 ? "hour" : "hours";
        count_text(h, sizeof h, secs < 3600 ? secs / 60 : hours);
        if (!secs)
            fmt(detail, sizeof detail, k == 3 ? "Your whole year \xc2\xb7 nothing yet" : "%s \xc2\xb7 nothing yet", U.title[k]);
        else if (k == 3)
            fmt(detail, sizeof detail, "Your whole year \xc2\xb7 %s %s", h, unit);
        else
            fmt(detail, sizeof detail, "%s \xc2\xb7 %s %s", U.title[k], h, unit);
        if (on)
            box(X0, y, X1 - X0, 54, 0xf0ffffffu, 12);
        else
            glass(X0, y, X1, y + 54, 12);
        text(k == 3 ? U.title[3] : names[k], X0 + 18, y + 18, 17, on ? 0xff16181cu : WHITE, LEFT, BOLD);
        text(detail, X0 + 18, y + 38, 13, on ? 0xff4a4f58u : SOFT, LEFT, PLAIN);
    }
}
static void draw_empty(void) {
    copy(cv, back, sizeof back);
    text("Recap", MID, 30, 20, WHITE, CENTER, BOLD);
    if (L.now < CLOCK_SET) {
        text("No Date Set", MID, 128, 22, WHITE, CENTER, BOLD);
        text("Recap counts your listening by day.", MID, 160, 15, SOFT, CENTER, PLAIN);
        text("Set the date in Settings to start.", MID, 182, 15, SOFT, CENTER, PLAIN);
    } else {
        text("No Listening Yet", MID, 128, 22, WHITE, CENTER, BOLD);
        text("Recap reads the log Q2 Pod keeps", MID, 160, 15, SOFT, CENTER, PLAIN);
        text("of the songs you hear. Play some", MID, 182, 15, SOFT, CENTER, PLAIN);
        text("music, then come back.", MID, 204, 15, SOFT, CENTER, PLAIN);
    }
}
static void draw(void) {
    if (U.mode == SHOW) draw_show(U.screen);
    else if (U.mode == PICK) draw_pick();
    else draw_empty();
}

/* ---- the screens' pictures: PNG, its data stored as it is ---- */
static u8 png[W * H * 3 + H + 2048];
static u32 crc_table[256];
static u32 crc(u32 c, const u8 *p, u32 n) {
    if (!crc_table[1])
        for (u32 i = 0; i < 256; ++i) {
            u32 v = i;
            for (int k = 0; k < 8; ++k) v = v & 1 ? 0xedb88320u ^ v >> 1 : v >> 1;
            crc_table[i] = v;
        }
    while (n--) c = crc_table[(c ^ *p++) & 255] ^ c >> 8;
    return c;
}
static u8 *put32(u8 *p, u32 v) {
    p[0] = (u8)(v >> 24), p[1] = (u8)(v >> 16), p[2] = (u8)(v >> 8), p[3] = (u8)v;
    return p + 4;
}
static u8 *chunk(u8 *p, const char *type, u32 n) { /* its length and type; the data comes next */
    p = put32(p, n);
    copy(p, type, 4);
    return p + 4;
}
static u8 *chunk_end(u8 *type, u8 *end) { return put32(end, ~crc(0xffffffffu, type, (u32)(end - type))); }
static u32 png_make(const u32 *px) {
    static const u8 magic[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
    u8 *p = png, *t;
    u32 raw = (W * 3 + 1) * H, a = 1, b = 0;
    copy(p, magic, 8), p += 8;
    t = (p = chunk(p, "IHDR", 13)) - 4;
    p = put32(put32(p, W), H);
    *p++ = 8, *p++ = 2, *p++ = 0, *p++ = 0, *p++ = 0;
    p = chunk_end(t, p);
    t = (p = chunk(p, "IDAT", 2 + raw + 5 * ((raw + 65534) / 65535) + 4)) - 4;
    *p++ = 0x78, *p++ = 1;
    u32 left = raw, row_at = 0, x = 0, y = 0;
    while (left) { /* stored blocks of up to 65535 bytes */
        u32 n = left > 65535 ? 65535 : left;
        left -= n;
        *p++ = !left, *p++ = (u8)n, *p++ = (u8)(n >> 8), *p++ = (u8)~n, *p++ = (u8)(~n >> 8);
        for (u32 k = 0; k < n; ++k) {
            u8 v;
            if (!row_at) v = 0; /* each row's filter: none */
            else {
                u32 c = px[y * W + x];
                v = (u8)(c >> (16 - 8 * ((row_at - 1) % 3)));
                if (row_at % 3 == 0) ++x;
            }
            if (++row_at == W * 3 + 1) row_at = 0, x = 0, ++y;
            *p++ = v;
            a += v;
            if (a >= 65521) a -= 65521;
            b += a;
            if (b >= 65521) b -= 65521;
        }
    }
    p = put32(p, b << 16 | a);
    p = chunk_end(t, p);
    t = (p = chunk(p, "IEND", 0)) - 4;
    p = chunk_end(t, p);
    return (u32)(p - png);
}
static int png_write(const u32 *px, const char *path) {
    char tmp[240];
    u32 n = png_make(px);
    fmt(tmp, sizeof tmp, "%s.tmp", path);
    long fd = p_open(tmp, 1);
    if (fd < 0) return 0;
    u32 put = 0;
    for (long k; put < n && (k = p_write(fd, png + put, n - put)) > 0;) put += (u32)k;
    p_close(fd);
    return put == n && !p_rename(tmp, path);
}
static const char *const files[] = { "01 Recap",           "02 Minutes",    "03 Top Song",  "04 Top Songs", "05 Top Artists",
                                     "06 When You Listen", "07 Top Albums", "08 New Finds", "09 Summary" };
/* one screen a call, drawn off the screen and written under <app>/userdata/<time>/ */
static void save_step(void) {
    char path[240];
    if (U.mode != SHOW || U.saved || U.save_failed) return;
    fmt(path, sizeof path, "%s/userdata", U.app_dir);
    if (!U.save_at) {
        p_mkdir(path);
        fmt(path, sizeof path, "%s/userdata/%s", U.app_dir, R.dir);
        p_mkdir(path);
    }
    fmt(path, sizeof path, "%s/userdata/%s/%s.png", U.app_dir, R.dir, files[U.save_at]);
    cv = canvas_b;
    draw_show(U.save_at);
    cv = canvas_a;
    if (!png_write(canvas_b, path)) U.save_failed = 1;
    else if (++U.save_at == SCREENS - 1) U.saved = 1;
    if ((U.saved || U.save_failed) && U.screen == SCREENS - 1) U.dirty = 1;
}

/* ---- moving about ---- */
static void pick_open(void) {
    U.mode = PICK, U.dirty = 1;
    plain_back();
}
static void show_open(int kind) {
    if (!U.seconds[kind]) return;
    window(kind);
    compute();
    if (!R.plays) return;
    plan_backs();
    U.mode = SHOW, U.screen = 0, U.end_sel = 0, U.dirty = 1;
    U.save_at = U.saved = U.save_failed = 0;
}
static void start(void) {
    tz_init();
    L.now = p_now();
    load_log();
    plain_back();
    U.mode = EMPTY, U.dirty = 1;
    if (L.now < CLOCK_SET || !L.nlisten) return;
    for (int k = 0; k < 4; ++k) {
        window(k);
        U.seconds[k] = window_seconds();
        fmt(U.title[k], sizeof U.title[k], "%s", R.title);
    }
    U.mode = PICK;
    U.sel = U.seconds[0] ? 0 : U.seconds[1] ? 1 : U.seconds[2] ? 2 : 3;
}
static void step(int d) { /* the wheel, a step on or back */
    U.dirty = 1;
    if (U.mode == PICK) {
        if (U.sel + d >= 0 && U.sel + d < 4) U.sel += d;
    } else if (U.mode == SHOW) {
        /* the end holds: the wheel stays on its buttons, and only Watch Again goes back */
        if (U.screen == SCREENS - 1) {
            if (U.end_sel + d >= 0 && U.end_sel + d < END_ROWS) U.end_sel += d;
        } else if (U.screen + d >= 0 && U.screen + d < SCREENS)
            U.screen += d, U.end_sel = 0;
    }
}
static void swipe(int d) { /* a swipe left is the next screen, a swipe right the one before; not on the end */
    if (U.mode == SHOW && U.screen < SCREENS - 1) step(d);
}
static void press(void) { /* Centre */
    U.dirty = 1;
    if (U.mode == EMPTY) U.quit = 1;
    else if (U.mode == PICK) show_open(U.sel);
    else if (U.screen < SCREENS - 1) ++U.screen;
    else if (U.end_sel == 0) U.screen = 0;
    else if (U.end_sel == 1) pick_open();
    else U.quit = 1;
}
static void back_out(void) { /* Return */
    if (U.mode == SHOW) pick_open();
    else U.quit = 1;
}
static void touch_up(int x, int y) {
    if (U.mode == PICK) {
        for (int k = 0; k < 4; ++k)
            if (x >= X0 && x < X1 && y >= 54 + 62 * k && y < 54 + 62 * k + 54) U.sel = k, press();
    } else if (U.mode == SHOW && U.screen == SCREENS - 1) {
        for (int k = 0; k < END_ROWS; ++k)
            if (x >= X0 && x < X1 && y >= 112 + 54 * k - YO && y < 112 + 54 * k - YO + 44) U.end_sel = k, press();
    } else if (U.mode == SHOW)
        step(x < W / 3 ? -1 : 1); /* the left third goes back */
    else
        press();
}
static int number(const char **s) {
    int n = 0, neg = 0;
    while (**s == ' ') ++*s;
    if (**s == '-') neg = 1, ++*s;
    while (**s >= '0' && **s <= '9') n = n * 10 + *(*s)++ - '0';
    return neg ? -n : n;
}
static void input(const char *s, u32 ms) {
    char kind = s[0], what = s[0] && s[1] == ' ' ? s[2] : 0;
    const char *r = kind == 'w' || !what || !s[3] ? s + 1 : s + 3;
    if (kind == 'w') {
        int travel = number(&r);
        if (ms - U.wheel_ms >= WHEEL_REST || (travel < 0) != (U.wheel < 0)) U.wheel = 0;
        U.wheel_ms = ms, U.wheel += travel;
        for (; U.wheel <= -WHEEL_STEP; U.wheel += WHEEL_STEP) step(1); /* clockwise: on */
        for (; U.wheel >= WHEEL_STEP; U.wheel -= WHEEL_STEP) step(-1);
    } else if (kind == 'k' && what) {
        int code = number(&r);
        if (what == 'd' && code == KEY_CENTER) press();
        if (what == 'u' && code == KEY_RETURN) back_out();
    } else if (kind == 't' && what == 'd') {
        U.touch_x = number(&r), U.touch_y = number(&r), U.touching = 1;
    } else if (kind == 't' && what == 'u') {
        int x = number(&r), y = number(&r), dx = x - U.touch_x, dy = y - U.touch_y;
        int moved = U.touching && dx * dx > 40 * 40 && dx * dx > dy * dy;
        U.touching = 0;
        if (moved) swipe(dx < 0 ? 1 : -1);
        else touch_up(x, y);
    }
}

#ifdef HOST
/* ---- the computer: every screen as a PNG, for a look without a Q2 ----
 *   recap-host OUT_DIR      with RECAP_ROOT the card's folder, RECAP_NOW the time, TZ the zone */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
static long p_open(const char *path, int write) { return open(path, write ? O_WRONLY | O_CREAT | O_TRUNC : O_RDONLY, 0644); }
static long p_read(long fd, void *buf, unsigned long n) { return read((int)fd, buf, n); }
static long p_write(long fd, const void *buf, unsigned long n) { return write((int)fd, buf, n); }
static void p_close(long fd) { close((int)fd); }
static long p_size(long fd) { return lseek((int)fd, 0, SEEK_END); }
static void p_seek(long fd, long at) { lseek((int)fd, at, SEEK_SET); }
static void p_mkdir(const char *path) { mkdir(path, 0755); }
static int p_rename(const char *from, const char *to) { return rename(from, to); }
static void *p_alloc(unsigned long n) { return calloc(1, n); }
static u32 p_now(void) { return getenv("RECAP_NOW") ? (u32)strtoul(getenv("RECAP_NOW"), 0, 10) : (u32)time(0); }
static const char *p_env(const char *name) { return getenv(name); }

static void shot(const char *dir, const char *name) {
    char path[400];
    draw();
    snprintf(path, sizeof path, "%s/%s.png", dir, name);
    if (!png_write(canvas_a, path)) fprintf(stderr, "could not write %s\n", path);
}
int main(int argc, char **argv) {
    const char *out = argc > 1 ? argv[1] : ".";
    char name[40];
    L.root = getenv("RECAP_ROOT") ? getenv("RECAP_ROOT") : ".";
    U.app_dir = out;
    start();
    printf("%u listens, %u songs, %u artists, %u albums\n", L.nlisten, L.nsong, L.nartist, L.nalbum);
    if (U.mode == EMPTY) {
        shot(out, "empty");
        return 0;
    }
    for (int k = 0; k < 4; ++k) {
        U.sel = k;
        snprintf(name, sizeof name, "pick-%d", k);
        if (k == 0 || k == 3) shot(out, name);
    }
    for (int k = 0; k < 4; ++k) {
        show_open(k);
        if (U.mode != SHOW) continue;
        printf("kind %d: %u plays, %u minutes, %u songs, %u artists, streak %u\n", k, R.plays, R.minutes, R.songs, R.artists, R.streak);
        for (int s = 0; s < SCREENS; ++s) printf("  %d: %s\n", s + 1, L.song[B.song[s]].album);
        for (int s = 0; s < SCREENS; ++s) {
            U.screen = s;
            if (s == SCREENS - 1)
                while (!U.saved && !U.save_failed) save_step();
            snprintf(name, sizeof name, "k%d-%02d", k, s + 1);
            shot(out, name);
        }
        pick_open();
    }
    /* the controls, as the Q2 sends them: down to the year, in, through to the end, and out */
    int ok = 1;
    U.sel = 0;
    input("w -30", 1000), input("w -60", 1010), input("w -28", 1020);
    ok &= U.mode == PICK && U.sel == 3;
    input("w 28", 2000);
    ok &= U.sel == 2;
    input("k d 218", 2100);
    ok &= U.mode == SHOW && U.screen == 0;
    for (int s = 1; s < SCREENS; ++s) input("k d 218", 2200), ok &= U.screen == s;
    input("w -28", 3000);
    ok &= U.end_sel == 1;
    input("w 28", 3010), input("w 28", 3300), input("w 28", 3600); /* back up past the top: the end holds */
    ok &= U.screen == SCREENS - 1 && U.end_sel == 0;
    input("t d 60 150", 3700), input("t u 300 150", 3710); /* a swipe right on the end: nothing */
    ok &= U.screen == SCREENS - 1;
    input("t d 100 120", 3800), input("t u 100 120", 3810); /* a tap on Watch Again */
    ok &= U.mode == SHOW && U.screen == 0;
    input("t d 300 150", 3900), input("t u 80 160", 3910); /* swipe left: on */
    ok &= U.screen == 1;
    input("t d 80 150", 4000), input("t u 300 140", 4010); /* swipe right: back */
    ok &= U.mode == SHOW && U.screen == 0;
    input("k u 170", 3200);
    ok &= U.mode == PICK && !U.quit;
    input("k u 170", 3300);
    ok &= U.quit;
    printf("controls: %s\n", ok ? "ok" : "FAILED");
    return !ok;
}

#else
/* ---- the Q2: raw MIPS o32 syscalls ---- */
long sc(long n, long a, long b, long c, long d, long e, long f);
__asm__(".text\n.set noreorder\n.globl sc\nsc:\n"
        "move $2, $4\nmove $4, $5\nmove $5, $6\nmove $6, $7\n"
        "lw $7, 16($29)\nlw $8, 20($29)\nlw $9, 24($29)\n"
        "addiu $29, $29, -32\nsw $8, 16($29)\nsw $9, 20($29)\n"
        "syscall\naddiu $29, $29, 32\n"
        "beqz $7, 1f\nnop\nsubu $2, $0, $2\n1: jr $31\nnop\n"
        ".globl __start\n__start:\n"
        "lw $4, 0($29)\naddiu $5, $29, 4\nli $8, -8\nand $29, $29, $8\naddiu $29, $29, -32\n"
        "jal main\nnop\nmove $4, $2\nli $2, 4246\nsyscall\n1: b 1b\nnop\n.set reorder\n");

#define SYS_read 4003
#define SYS_write 4004
#define SYS_open 4005
#define SYS_close 4006
#define SYS_unlink 4010
#define SYS_lseek 4019
#define SYS_rename 4038
#define SYS_mkdir 4039
#define SYS_ioctl 4054
#define SYS_mmap 4090
#define SYS_bind 4169
#define SYS_recv 4175
#define SYS_socket 4183
#define SYS_poll 4188
#define SYS_clock_gettime 4263
#define FBIOGET_VSCREENINFO 0x4600
#define FBIOGET_FSCREENINFO 0x4602
#define FBIOPAN_DISPLAY 0x4606
#define O_RDWR 2
#define O_WRONLY 1
#define O_CREAT 0x100
#define O_TRUNC 0x200
#define O_CLOEXEC 0x80000
#define MSG_DONTWAIT 0x40

void *memset(void *p, int v, __SIZE_TYPE__ n) {
    volatile u8 *d = p;
    while (n--) *d++ = (u8)v;
    return p;
}
void *memcpy(void *p, const void *s, __SIZE_TYPE__ n) {
    volatile u8 *d = p;
    const u8 *q = s;
    while (n--) *d++ = *q++;
    return p;
}

static char **env;
static long p_open(const char *path, int write) {
    return sc(SYS_open, (long)path, write ? O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC : O_CLOEXEC, 0644, 0, 0, 0);
}
static long p_read(long fd, void *buf, unsigned long n) { return sc(SYS_read, fd, (long)buf, (long)n, 0, 0, 0); }
static long p_write(long fd, const void *buf, unsigned long n) { return sc(SYS_write, fd, (long)buf, (long)n, 0, 0, 0); }
static void p_close(long fd) { sc(SYS_close, fd, 0, 0, 0, 0, 0); }
static long p_size(long fd) { return sc(SYS_lseek, fd, 0, 2, 0, 0, 0); }
static void p_seek(long fd, long at) { sc(SYS_lseek, fd, at, 0, 0, 0, 0); }
static void p_mkdir(const char *path) { sc(SYS_mkdir, (long)path, 0755, 0, 0, 0, 0); }
static int p_rename(const char *from, const char *to) { return (int)sc(SYS_rename, (long)from, (long)to, 0, 0, 0, 0); }
static void *p_alloc(unsigned long n) { /* private, anonymous (0x800 on MIPS), zeroed by the kernel */
    long p = sc(SYS_mmap, 0, (long)((n + 4095) & ~4095ul), 3, 0x802, -1, 0);
    return p < 0 && p > -4096 ? 0 : (void *)p;
}
static u32 p_now(void) {
    long ts[2] = { 0, 0 };
    sc(SYS_clock_gettime, 0, (long)ts, 0, 0, 0, 0); /* CLOCK_REALTIME */
    return (u32)ts[0];
}
static u32 now_ms(void) {
    long ts[2] = { 0, 0 };
    sc(SYS_clock_gettime, 1, (long)ts, 0, 0, 0, 0); /* CLOCK_MONOTONIC */
    return (u32)ts[0] * 1000u + (u32)ts[1] / 1000000u;
}
static const char *p_env(const char *name) {
    for (char **e = env; e && *e; ++e) {
        const char *v = *e, *k = name;
        while (*k && *v == *k) ++v, ++k;
        if (!*k && *v == '=') return v + 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    static char dir[200];
    unsigned var[40], fix[17];
    env = argv + argc + 1; /* the environment, after argv's NULL */
    int fb = (int)sc(SYS_open, (long)"/dev/fb0", O_RDWR | O_CLOEXEC, 0, 0, 0, 0);
    if (fb < 0 || sc(SYS_ioctl, fb, FBIOGET_VSCREENINFO, (long)var, 0, 0, 0) ||
        sc(SYS_ioctl, fb, FBIOGET_FSCREENINFO, (long)fix, 0, 0, 0))
        return 1;
    unsigned line = fix[11] / 4, y0 = var[5], back_page = y0 ? 0 : W; /* the player's other page */
    /* the Q2's panel only: 320 x 375 portrait, 32 bpp, red at 16, two pages */
    if (var[0] != H || var[1] != W || var[3] < 2 * W || var[6] != 32 || var[8] != 16 || line < H || 2 * W * line * 4 > fix[5])
        return 1;
    u32 *mem = (u32 *)sc(SYS_mmap, 0, (long)fix[5], 3, 1, fb, 0); /* RW, MAP_SHARED */
    if ((long)mem < 0 && (long)mem > -4096) return 1;

    struct {
        unsigned short family;
        char path[108];
    } addr = { 1, INPUT_SOCK };                       /* AF_UNIX */
    int sock = (int)sc(SYS_socket, 1, 1, 0, 0, 0, 0); /* SOCK_DGRAM, MIPS numbering */
    sc(SYS_unlink, (long)INPUT_SOCK, 0, 0, 0, 0, 0);
    if (sock >= 0) sc(SYS_bind, sock, (long)&addr, sizeof addr, 0, 0, 0);

    /* beside the program: Q2 Pod's Q2_APP_DIR, or the program's own folder */
    const char *app = p_env("Q2_APP_DIR");
    if (app && *app)
        fmt(dir, sizeof dir, "%s", app);
    else {
        int slash = 0;
        const char *self = argc > 0 ? argv[0] : "";
        for (int k = 0; self[k] && k < 190; ++k)
            if (self[k] == '/') slash = k;
        for (int k = 0; k < slash; ++k) dir[k] = self[k];
        dir[slash] = 0;
        if (!slash) dir[0] = '.', dir[1] = 0;
    }
    U.app_dir = dir;
    L.root = "/mnt/mmc";
    start();
    while (!U.quit) {
        int saving = U.mode == SHOW && !U.saved && !U.save_failed && !U.dirty;
        struct {
            int fd;
            short events, revents;
        } p = { sock, 1, 0 };
        sc(SYS_poll, (long)&p, sock >= 0, U.dirty || saving ? 0 : 1000, 0, 0, 0);
        char msg[64];
        int got = 0;
        for (long n; sock >= 0 && (n = sc(SYS_recv, sock, (long)msg, sizeof msg - 1, MSG_DONTWAIT, 0, 0)) > 0; got = 1)
            msg[n] = 0, input(msg, now_ms());
        if (U.quit) break;
        if (!U.dirty) {
            if (saving && !got) save_step();
            continue;
        }
        U.dirty = 0;
        draw();
        /* turned clockwise onto the portrait panel: view (x, y) is panel (H-1-y, x) */
        u32 *page = mem + back_page * line;
        for (int py = 0; py < W; ++py) {
            u32 *row = page + (unsigned)py * line;
            const u32 *src = canvas_a + (H - 1) * W + py;
            for (int px = 0; px < H; ++px, src -= W) row[px] = *src;
        }
        var[5] = back_page;
        sc(SYS_ioctl, fb, FBIOPAN_DISPLAY, (long)var, 0, 0, 0);
        back_page = back_page ? 0 : W;
    }
    if (var[5] != y0) var[5] = y0, sc(SYS_ioctl, fb, FBIOPAN_DISPLAY, (long)var, 0, 0, 0);
    sc(SYS_unlink, (long)INPUT_SOCK, 0, 0, 0, 0, 0);
    return 0;
}
#endif

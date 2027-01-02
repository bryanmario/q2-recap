/* Recap (q2-recap): your listening, played back as a story, on the Shanling Q2 running Q2 Pod.
 *
 * Q2 Pod writes a line for every song you hear to its scrobble log on the card. Recap reads that
 * log, counts a time you pick (the last 7 days, 30 days, 3 months, or the year) and shows it as
 * ten screens: your minutes, top song, top songs, top artists, when you listen, top genres, top
 * albums, new finds and longest streak, and a summary. Each screen is also saved as a PNG beside
 * the program. Nothing leaves the Q2 and nothing but those pictures is written.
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
#define SCREENS 11            /* ten and the end */
#define S_END (SCREENS - 1)
#define S_GENRES 6
#define S_ALBUMS 7
#define RANKS 5               /* a ranked screen's entries */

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
static u32 p_ms(void);
static u32 p_mtime(const char *path);
static void p_dir(const char *path, void (*found)(const char *name)); /* each name in it */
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
    const char *root, *library, *config; /* the card, the Q2's music library, its settings */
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

/* ---- genres: the log has none, so each song's is looked up in the Q2's own music library ----
 * An SQLite file (/mnt/data/database.db), read page by page and never written: songtable's songer,
 * name and style. Every number read from it is checked before it is used; a file that is missing,
 * being rewritten or of another shape leaves songs without a genre, and the genres' screen out. */
#define GENRES 250
#define LEVELS 8
static struct {
    char name[GENRES][32];
    u32 hash[GENRES], n;
    u8 *of; /* each song's, its number plus 1; 0 unknown */
    int read;
    long fd;
    u32 page, usable, pages, visits;
    u8 *buf[LEVELS];
    int at[3]; /* the columns: artist, title, genre */
    u32 root;
} G;
static u32 be16(const u8 *p) { return (u32)p[0] << 8 | p[1]; }
/* the varint at *p, before end; its low 32 bits (a length is never more) */
static u32 varint(const u8 **p, const u8 *end) {
    u32 v = 0;
    for (int k = 0; k < 9 && *p < end; ++k) {
        u8 b = *(*p)++;
        v = k < 8 ? v << 7 | (b & 127) : v << 8 | b;
        if (k < 8 && !(b & 128)) break;
    }
    return v;
}
/* A row's text columns want[0..n), each cut to 512 with a NUL ("" for none), of the record at p;
 * *number is column num's integer. */
static void record(const u8 *p, const u8 *end, const int *want, int n, char out[][512], int num, u32 *number) {
    const u8 *start = p, *h = p;
    u32 head = varint(&h, end), at = head;
    for (int k = 0; k < n; ++k) out[k][0] = 0;
    if (head > (u32)(end - start)) return;
    for (int col = 0; h < start + head; ++col) {
        u32 type = varint(&h, start + head), len = type >= 12 ? (type - 12) / 2 : type < 5 ? type : type == 5 ? 6 : type < 8 ? 8 : 0;
        if (len > 1u << 20 || at + len > (u32)(end - start)) return; /* past the page: a long row's tail */
        for (int k = 0; k < n; ++k)
            if (want[k] == col && type >= 13 && type & 1) {
                u32 cut = len < 511 ? len : 511;
                copy(out[k], start + at, cut);
                out[k][cut] = 0;
            }
        if (col == num && type >= 1 && type <= 4)
            for (u32 b = *number = 0; b < len; ++b) *number = *number << 8 | start[at + b];
        at += len;
    }
}
static int page_get(u32 n, int level) {
    if (!n || n > G.pages || level >= LEVELS || ++G.visits > 2 * G.pages + 16) return 0;
    p_seek(G.fd, (long)((n - 1) * G.page));
    u32 got = 0;
    for (long k; got < G.page && (k = p_read(G.fd, G.buf[level] + got, G.page - got)) > 0;) got += (u32)k;
    return got == G.page;
}
static void walk(u32 n, int level, void (*row)(const u8 *, const u8 *)) {
    if (!page_get(n, level)) return;
    u8 *b = G.buf[level], *h = b + (n == 1 ? 100 : 0), *end = b + G.usable;
    u32 cells = be16(h + 3), leaf = h[0] == 13;
    if (!leaf && h[0] != 5) return;
    const u8 *ptr = h + (leaf ? 8 : 12);
    if (ptr + 2 * cells > end) return;
    for (u32 k = 0; k < cells; ++k) {
        u32 at = be16(ptr + 2 * k);
        if (at + 4 > G.usable) continue;
        const u8 *p = b + at;
        if (!leaf) {
            walk(be32(p), level + 1, row);
            continue;
        }
        u32 size = varint(&p, end), most = G.usable - 35;
        varint(&p, end); /* the row's number */
        if (size > most) { /* the rest is on other pages */
            u32 least = (G.usable - 12) * 32 / 255 - 23, here = least + (size - least) % (G.usable - 4);
            size = here <= most ? here : least;
        }
        if (size <= (u32)(end - p)) row(p, p + size);
    }
    if (!leaf) walk(be32(h + 8), level + 1, row);
}
static int word_at(const char *s, const char *word) { /* s begins with word, and a space after it */
    while (*word && lower((u8)*s) == lower((u8)*word)) ++s, ++word;
    return !*word && (*s == ' ' || *s == '\t' || *s == '\n');
}
static void schema_row(const u8 *p, const u8 *end) {
    static const int want[] = { 1, 4 };
    static const char *const names[] = { "songer", "name", "style" };
    static char t[2][512];
    u32 root = 0;
    record(p, end, want, 2, t, 3, &root);
    if (!seq_nocase(t[0], "songtable") || !word_at(t[1], "create")) return;
    const char *s = t[1];
    while (*s && *s != '(') ++s;
    int col = 0, deep = 0;
    for (; *s; ++s) { /* where each column is defined */
        if ((*s == '(' || *s == ',') && deep == (*s == ',')) {
            const char *w = s + 1;
            while (*w == ' ' || *w == '\t' || *w == '\n') ++w;
            col += *s == ',';
            for (int k = 0; k < 3; ++k)
                if (word_at(w, names[k])) G.at[k] = col;
        }
        deep += (*s == '(') - (*s == ')');
    }
    G.root = root;
}
static void song_row(const u8 *p, const u8 *end) {
    static char t[3][512];
    record(p, end, G.at, 3, t, -1, 0);
    if (!t[0][0] || !t[1][0] || !t[2][0]) return;
    u32 hash = fnv(fnv(FNV_SEED, t[0], 1), t[1], 1), song = NONE;
    for (u32 k = hash & L.tab_mask; L.song_tab[k]; k = (k + 1) & L.tab_mask) {
        const song_t *s = &L.song[L.song_tab[k] - 1];
        if (s->hash != hash || !seq_nocase(s->artist, t[0]) || !seq_nocase(s->title, t[1])) continue;
        song = L.song_tab[k] - 1;
        break;
    }
    if (song == NONE || G.of[song]) return;
    u32 h = fnv(FNV_SEED, t[2], 1), k = 0;
    while (k < G.n && G.hash[k] != h) ++k;
    if (k == G.n) {
        if (k == GENRES) return;
        unsigned cut = slen(t[2]);
        if (cut > sizeof G.name[0] - 1) /* a whole character's end */
            for (cut = sizeof G.name[0] - 1; cut && ((u8)t[2][cut] & 0xc0) == 0x80;) --cut;
        copy(G.name[k], t[2], cut);
        G.name[k][cut] = 0, G.hash[k] = h, ++G.n;
    }
    G.of[song] = (u8)(k + 1);
}
static void load_genres(void) {
    u8 head[100];
    if (G.read) return;
    G.read = 1, G.of = p_alloc(L.nsong + 1);
    if (!G.of || (G.fd = p_open(L.library, 0)) < 0) return;
    long size = p_size(G.fd);
    p_seek(G.fd, 0);
    if (size > 512 && p_read(G.fd, head, 100) == 100 && be32(head) == 0x53514c69u && be32(head + 4) == 0x74652066u) { /* SQLite f */
        G.page = be16(head + 16) == 1 ? 65536 : be16(head + 16), G.usable = G.page - head[20];
        G.pages = G.page >= 512 ? (u32)size / G.page : 0;
        u8 *b = G.pages ? p_alloc(LEVELS * G.page) : 0;
        for (int k = 0; k < LEVELS; ++k) G.buf[k] = b + (u32)k * G.page;
        G.at[0] = G.at[1] = G.at[2] = -1;
        if (b) walk(1, 0, schema_row);
        if (G.root && G.at[0] >= 0 && G.at[1] >= 0 && G.at[2] >= 0) G.visits = 0, walk(G.root, 0, song_row);
    }
    p_close(G.fd);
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
    u32 album[RANKS], album_plays[RANKS], nalbum;
    u32 genre[RANKS], genre_plays[RANKS], ngenre;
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
    R.plays = R.minutes = R.prev_minutes = R.ntop = R.nartist = R.nalbum = R.ngenre = 0;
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
    for (; R.nalbum < RANKS; ++R.nalbum) {
        u32 best = NONE;
        for (u32 a = 0; a < L.nalbum; ++a) {
            if (!L.lplays[a] || (best != NONE && L.lplays[a] <= L.lplays[best])) continue;
            u32 k = 0;
            while (k < R.nalbum && R.album[k] != a) ++k;
            if (k == R.nalbum) best = a;
        }
        if (best == NONE) break;
        R.album[R.nalbum] = best, R.album_plays[R.nalbum] = L.lplays[best];
    }
    static u32 tally[GENRES];
    zero(tally, GENRES);
    for (u32 i = 0; G.of && i < L.nsong; ++i)
        if (G.of[i]) tally[G.of[i] - 1] += L.plays[i];
    for (; R.ngenre < RANKS; ++R.ngenre) {
        u32 best = 0;
        for (u32 g = 1; g < G.n; ++g)
            if (tally[g] > tally[best]) best = g;
        if (!tally[best]) break;
        R.genre[R.ngenre] = best, R.genre_plays[R.ngenre] = tally[best], tally[best] = 0;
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
    u8 part; /* of the advance, 1/256 px */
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
    while (*s) {
        const glyph_t *g = font_glyph(f, next_char(&s));
        w += g->adv * 256 + g->part;
    }
    return (w + 128) >> 8;
}
/* s on one line centred on height yc: from x, centred on x, or ending at x */
static void text(const char *s, int x, int yc, int px, u32 color, int align, int weight) {
    const fset_t *f = font_set(weight, px);
    int top = yc - f->line / 2;
    if (align != LEFT) x -= text_w(s, px, weight) * align / 2;
    int pen = x * 256 + 128;
    while (*s) {
        const glyph_t *g = font_glyph(f, next_char(&s));
        const u8 *bits = font_blob + g->off;
        x = pen >> 8;
        for (int j = 0; j < g->h; ++j) {
            int y = top + g->top + j;
            if (y < 0 || y >= H) continue;
            for (int i = 0; i < g->w; ++i) {
                int at = x + g->left + i;
                u32 a = bits[j * g->w + i];
                if (a && at >= 0 && at < W) blend(&cv[y * W + at], color, a);
            }
        }
        pen += g->adv * 256 + g->part;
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

/* The picture behind a screen: a song's cover onto a grid of 8 px cells, smoothed (make_grid),
 * then drawn back between the cells and dimmed (paint_back), a light cover more. With no cover, a slope of the tile's
 * colour. */
#define GW 47
#define GH 40
#define DIM 132 /* of 256 */
#define PASSES 5 /* the cover's own shapes gone, its colours left */
/* how light an 8.8 colour is, of 65535 */
static u32 light_of(const u32 *v) {
    static const u32 part[3] = { 13933, 46871, 4732 }; /* .2126 .7152 .0722 of 65536 */
    u32 sum = 0;
    for (int c = 0; c < 3; ++c) {
        u32 x = v[c] > 65280 ? 65535 : v[c] * 257 / 256, y = (x * 20008 >> 16) + 44708; /* sRGB's curve, nearly */
        y = ((x >> 1) * y >> 15) + 821;
        sum += ((x >> 1) * y >> 15) * (part[c] >> 4) >> 12;
    }
    return sum;
}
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
    for (int pass = 0; pass < PASSES; ++pass) {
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
    u32 dim = 256; /* down until white words read 10 to 1 on the lightest cell */
    for (int j = 0; j < GH; ++j)
        for (int i = 0; i < GW; ++i)
            for (; dim > 64; dim -= 4) {
                u32 v[3];
                for (int ch = 0; ch < 3; ++ch) v[ch] = g[j][i][ch] * dim * DIM >> 8;
                if (light_of(v) <= 3604) break;
            }
    for (int j = 0; dim < 256 && j < GH; ++j)
        for (int i = 0; i < GW; ++i)
            for (int ch = 0; ch < 3; ++ch) g[j][i][ch] = (u16)(g[j][i][ch] * dim >> 8);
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
 * minutes, the top songs, when you listen, the genres) take the next most played songs whose albums
 * no other screen has yet, so the colours change as you go. */
static struct {
    u32 song[SCREENS];
    char made[SCREENS];
    grid_t grid[SCREENS];
    int on; /* the screen painted in back, or -1 */
} B;
static u32 album_of(u32 song) { return L.song[song].album_id != NONE ? L.song[song].album_id : 0x80000000u | song; }
static void plan_backs(void) {
    static const int others[] = { 0, 1, 3, 5, S_GENRES, 8 };
    u32 used[SCREENS], nused = 0, next = 1;
    for (int k = 0; k < SCREENS; ++k) B.song[k] = NONE, B.made[k] = 0;
    B.on = -1;
    if (!R.ntop) return;
    B.song[2] = B.song[9] = B.song[S_END] = R.top[0];
    B.song[4] = R.nartist ? R.artist[0].song : R.top[0];
    B.song[S_ALBUMS] = R.nalbum ? L.lbest[R.album[0]] : R.top[0];
    B.song[8] = R.new_song;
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
/* ---- how the owner keeps the Q2: light or dark, the clock's 12 or 24 hours ---- */
static struct {
    const char *text; /* config.ini */
    int light, h24;
} S;
static int setting(const char *section, const char *key, int none) {
    int in = 0;
    unsigned ns = slen(section), nk = slen(key);
    for (const char *p = S.text; p && *p;) {
        unsigned k = 0;
        if (*p == '[') {
            while (k < ns && p[1 + k] == section[k]) ++k;
            in = k == ns && p[1 + k] == ']';
        } else if (in) {
            while (k < nk && p[k] == key[k]) ++k;
            if (k == nk && p[k] == '=' && p[k + 1] >= '0' && p[k + 1] <= '9') {
                int v = 0;
                for (p += k + 1; *p >= '0' && *p <= '9' && v < 100000; ++p) v = v * 10 + *p - '0';
                return v;
            }
        }
        while (*p && *p++ != '\n') {}
    }
    return none;
}
static void settings_read(void) {
    u32 n = 0;
    S.text = (const char *)slurp(L.config, &n, 0);
    S.h24 = setting("SYSSET", "TIME24H", 0) == 1;
    int light = setting("IPOD", "LIGHT", 0); /* 0 dark, 1 light, 2 by the time of day */
    if (light == 2) {
        date_t t;
        local(L.now, &t);
        int from = setting("IPOD", "LIGHTFROM", 700), until = setting("IPOD", "LIGHTUNTIL", 1900), at = t.hour * 100 + t.min;
        light = from < until ? at >= from && at < until : from > until && (at >= from || at < until);
    }
    S.light = light == 1;
}

/* ---- the screens' pieces ---- */
#define SOFT 0xffe1e6eeu
#define WHITE 0xffffffffu
#define TOP 36 /* the top line's rows */
#define X0 28
#define X1 347
#define MID 187
#define INK (S.light ? 0xff111214u : 0xfff4f5f7u)
#define INK2 (S.light ? 0xff5f6368u : 0xffa6a9aeu)

static u32 mix(u32 a, u32 b, int k, int of) { /* a to b, k of `of` on the way */
    u32 out = 0;
    for (int sh = 0; sh < 24; sh += 8) out |= (u32)(((int)(a >> sh & 255) * (of - k) + (int)(b >> sh & 255) * k + of / 2) / of) << sh;
    return out;
}
typedef struct {
    int n, pos[3]; /* % */
    u32 rgb[3];
} stops_t;
static u32 stop_at(const stops_t *s, int j, int h) { /* row j of h */
    int p = (2 * j + 1) * 12800 / h, k = 0; /* 1/256 % */
    while (k + 2 < s->n && p > s->pos[k + 1] * 256) ++k;
    int lo = s->pos[k] * 256, hi = s->pos[k + 1] * 256;
    p = p < lo ? 0 : p > hi ? hi - lo : p - lo;
    return mix(s->rgb[k], s->rgb[k + 1], p, hi - lo);
}
/* how much of pixel (i, j) a box w x h with corners of r covers, of 255 */
static u32 covered(int i, int j, int w, int h, int r) {
    if (i < 0 || j < 0 || i >= w || j >= h) return 0;
    int cx = i < r ? r : i >= w - r ? w - r : -1, cy = j < r ? r : j >= h - r ? h - r : -1;
    return cx < 0 || cy < 0 ? 255 : disc_cover(i, j, 2 * cx, 2 * cy, r);
}
enum { LIT, LIT_WHITE, GLASS };
static void look(int x, int y, int w, int h, int r, int kind) {
    static const stops_t fill[] = { { 3, { 0, 20, 100 }, { 0x3f8ff6, 0x2271e0, 0x0a52bc } },
                                    { 2, { 0, 100, 0 }, { 0xffffff, 0xe4e8ee, 0 } },
                                    { 2, { 0, 100, 0 }, { 0xffffff, 0xffffff, 0 } } };
    static const u32 soft[] = { 102, 58, 27, 10, 3 }; /* a soft shadow, by the px from the edge, of 255 */
    u32 shadow = kind == LIT ? (S.light ? 0x61083278u : 0x99000000u) : kind == LIT_WHITE ? 0x40000000u : 0;
    u32 top = kind == LIT ? (S.light ? 0x6bffffffu : 0x5cffffffu) : kind == GLASS ? 0x3dffffffu : 0,
        foot = kind != LIT ? 0 : S.light ? 0x47001446u : 0x59000000u, ring = kind == GLASS ? 0x1affffffu : 0;
    int out = shadow ? 6 : 0;
    for (int j = -out; j < h + out; ++j) {
        if (y + j < 0 || y + j >= H) continue;
        u32 row = (kind == GLASS ? 43u << 24 : 0xff000000u) | (j >= 0 && j < h ? stop_at(&fill[kind], j, h) : 0);
        for (int i = -out; i < w + out; ++i) {
            if (x + i < 0 || x + i >= W) continue;
            u32 *d = &cv[(y + j) * W + x + i], c = covered(i, j, w, h, r);
            if (i > 0 && i < w - 1 && j > 0 && j < h - 1 && ((i >= r && i < w - r) || (j >= r && j < h - r))) {
                blend(d, row, 255);
                continue;
            }
            if (c < 255 && shadow) { /* 1 px down */
                u32 last = covered(i, j - 1, w, h, r), s = last / 2;
                for (int g = 1; g <= 5 && last < 255; ++g) {
                    u32 k = covered(i + g, j - 1 + g, w + 2 * g, h + 2 * g, r + g);
                    s += (k - last) * soft[g - 1] / 255, last = k;
                }
                blend(d, shadow, s);
            }
            if (!c) continue;
            blend(d, row, c);
            if (ring) blend(d, ring, c * (255 - covered(i - 1, j - 1, w - 2, h - 2, r - 1)) / 255);
            if (foot) blend(d, foot, c * (255 - covered(i, j + 1, w, h, r)) / 255);
            if (top) blend(d, top, c * (255 - covered(i, j - 1, w, h, r)) / 255);
        }
    }
}

/* the pictures: art.bin (tools/art.py), 52 px squares in RGBA, then the bolt's 19 x 28 of alpha */
extern const u8 art_blob[];
__asm__(".section .rodata\n.balign 4\n.globl art_blob\nart_blob:\n.incbin \"art.bin\"\n.balign 4\n.text\n");
enum { ART_7, ART_30, ART_90, ART_YEAR, ART_SAVED, ART_BOLT };
#define ART_PX 52
static void art(int which, int x, int y) {
    const u8 *p = art_blob + which * ART_PX * ART_PX * 4;
    int bolt = which == ART_BOLT, w = bolt ? 19 : ART_PX, h = bolt ? 28 : ART_PX;
    for (int j = 0; j < h; ++j)
        for (int i = 0; i < w; ++i, p += bolt ? 1 : 4) {
            if (x + i < 0 || x + i >= W || y + j < 0 || y + j >= H) continue;
            u32 a = bolt ? p[0] : p[3];
            if (a) blend(&cv[(y + j) * W + x + i], bolt ? WHITE : 0xff000000u | (u32)p[0] << 16 | (u32)p[1] << 8 | p[2], a);
        }
}
/* s about the row y, in w from x, cut to fit; its width */
static int words_at(const char *s, int x, int y, int w, int px, u32 color, int align, int weight) {
    char f[256];
    int got = text_w(fit(f, sizeof f, s, px, weight, w), px, weight);
    text(f, align == LEFT ? x : align == CENTER ? x + (w - got) / 2 : x + w - got, y, px, color, LEFT, weight);
    return got;
}
/* the same on a story's screen, where Q2 Core's odd sizes stand half a row lower */
static int words(const char *s, int x, int y, int w, int px, u32 color, int align, int weight) {
    return words_at(s, x, px == 17 ? y + 1 : px == 21 ? y - 1 : y, w, px, color, align, weight);
}
static void mid(const char *s, int y, int px, u32 color, int weight) { words(s, 14, y, 347, px, color, CENTER, weight); }
static void glass(int x0, int y0, int x1, int y1, int radius) { look(x0, y0, x1 - x0, y1 - y0, radius, GLASS); }
static void label(const char *s, int y) { mid(s, y, 17, SOFT, BOLD); }
static void sub(const char *s, int y) { mid(s, y, 17, SOFT, PLAIN); }
static void pill(const char *s, int y) {
    int half = text_w(s, 17, BOLD) / 2 + 24;
    half = half < 110 ? 110 : half > 170 ? 170 : half;
    glass(MID - half, y, MID + half, y + 40, 20);
    mid(s, y + 20, 17, WHITE, BOLD);
}
static void line(int x, int y, int w) { box(x, y, w, 1, 0x3cffffffu, 0); }
static void plays_text(char *out, unsigned size, u32 n) {
    char num[16];
    count_text(num, sizeof num, n);
    fmt(out, size, n == 1 ? "1 play" : "%s plays", num);
}
/* the top line: where you are, and the time */
static void bar(const char *title, u32 ink) {
    char s[16];
    date_t t;
    local(L.now, &t);
    if (S.h24) fmt(s, sizeof s, "%02u:%02u", (u32)t.hour, (u32)t.min);
    else fmt(s, sizeof s, "%d:%02u %s", (t.hour + 11) % 12 + 1, (u32)t.min, t.hour < 12 ? "AM" : "PM");
    int w = L.now < CLOCK_SET ? 0 : words_at(s, 221, 20, 100, 17, ink, RIGHT, PLAIN);
    words_at(title, 57, 20, 321 - w - 9 - 57, 17, ink, LEFT, BOLD);
}

/* ---- the story's screens ---- */
#define START_Y 230 /* the start's line, 40 high */
static void open_screen(void) {
    int px = 58;
    while (px > 38 && text_w(R.title, px, BOLD) > 340) px -= 4;
    label(R.top_label, 84);
    mid(R.title, 132, px, WHITE, BOLD);
    mid(R.under, 180, 21, WHITE, BOLD);
    pill("Press Center to Start", START_Y);
}
static void time_screen(void) {
    char n[24], s[72];
    const char *unit = R.minutes == 1 ? "minute" : "minutes";
    label("You Listened For", 58);
    count_text(n, sizeof n, R.minutes);
    mid(n, 92, 48, WHITE, BOLD);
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
    sub(s, 128);
    u32 most = R.bars[R.best] ? R.bars[R.best] : 1;
    int bw = R.nbars <= 13 ? 16 : 6, base = 246;
    for (u32 k = 0; k < R.nbars; ++k) {
        int x = X0 + (int)k * (X1 - X0 - bw) / (int)(R.nbars - 1), h = (int)(R.bars[k] / 60 * 94 / (most / 60 ? most / 60 : 1));
        h = h < 3 ? 3 : h > 94 ? 94 : h;
        box(x, base - h, bw, h, k == R.best ? WHITE : 0x6effffffu, bw >= 8 ? 3 : 0);
        if (R.bar_letters[k]) {
            char one[2] = { R.bar_letters[k], 0 };
            words(one, x - 6, base + 13, bw + 12, 17, k == R.best ? WHITE : SOFT, CENTER, BOLD);
        }
    }
    mid(R.best_text, 280, 17, WHITE, BOLD);
}
static void song_screen(void) {
    char s[64];
    label("Your Top Song", 58);
    if (!R.ntop) return;
    const song_t *t = &L.song[R.top[0]];
    song_cover(R.top[0], MID - 54, 74, 108);
    mid(t->title, 201, 21, WHITE, BOLD);
    sub(t->artist, 225);
    plays_text(s, sizeof s, R.top_plays[0]);
    if (R.song_day[0] && R.top_plays[0] > 1) fmt(s + slen(s), sizeof s - slen(s), " \xc2\xb7 most on %s", R.song_day);
    pill(s, 246);
}
/* Row i of a panel of ranks from y0, rows h high, number n: the line over it, its number and its
 * plays; the width its name has from x. */
static int rank(int i, int n, int y0, int h, u32 plays, int x) {
    char s[24];
    int y = y0 + h * i + h / 2;
    if (i) line(X0 + 14, y0 + h * i, X1 - X0 - 28);
    fmt(s, sizeof s, "%d", n);
    words(s, X0 + 14, y, 14, 17, SOFT, LEFT, BOLD);
    plays_text(s, sizeof s, plays);
    return X1 - 24 - words(s, X1 - 124, y, 110, 17, SOFT, RIGHT, PLAIN) - x;
}
static void cover_rank(int i, const char *artist, const char *album, const char *name, u32 plays) {
    int y = 72 + 44 * i + 22, x = X0 + 78, room = rank(i, i + 1, 72, 44, plays, x);
    draw_cover(artist, album, X0 + 34, y - 17, 34);
    words(name, x, y - 9, room, 17, WHITE, LEFT, BOLD);
    words(artist, x, y + 10, room, 17, SOFT, LEFT, PLAIN);
}
static void name_panel(int n) { /* from the second on, under the first's own place */
    if (n > 1) glass(X0, 148, X1, 148 + 36 * (n - 1), 22);
}
static void name_rank(int i, const char *name, u32 plays) {
    int x = X0 + 36, room = rank(i - 1, i + 1, 148, 36, plays, x);
    words(name, x, 148 + 36 * i - 18, room, 17, WHITE, LEFT, BOLD);
}
static void songs_screen(void) {
    int rows = R.ntop < RANKS ? (int)R.ntop : RANKS;
    label("Your Top Songs", 58);
    if (rows) glass(X0, 72, X1, 72 + 44 * rows, 22);
    for (int i = 0; i < rows; ++i) {
        const song_t *t = &L.song[R.top[i]];
        cover_rank(i, t->artist, t->album, t->title, R.top_plays[i]);
    }
}
static void artists_screen(void) {
    char n[40];
    label("Your Top Artists", 58);
    if (!R.nartist) return;
    song_cover(R.artist[0].song, X0, 76, 60);
    words(L.artist[R.artist[0].id].name, X0 + 74, 95, X1 - X0 - 74, 21, WHITE, LEFT, BOLD);
    plays_text(n, sizeof n, R.artist[0].plays);
    fmt(n + slen(n), sizeof n - slen(n), " \xc2\xb7 your #1");
    words(n, X0 + 74, 119, X1 - X0 - 74, 17, SOFT, LEFT, PLAIN);
    name_panel((int)R.nartist);
    for (int i = 1; i < (int)R.nartist; ++i) name_rank(i, L.artist[R.artist[i].id].name, R.artist[i].plays);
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
    label(an[R.persona], 58);
    mid(who[R.persona], 91, 36, WHITE, BOLD);
    sub(says[R.persona], 124);
    for (int k = 0; k < 4; ++k) {
        int y = 168 + 34 * k, pct = (int)(R.part[k] * 100 / all), on = k == R.persona;
        int len = 156 * pct / (int)(most > 40 ? most : 40);
        words(part[k], X0 + 4, y, 100, 17, WHITE, LEFT, BOLD);
        box(134, y - 5, 156, 10, 0x2dffffffu, 5);
        if (len >= 10) box(134, y - 5, len, 10, on ? WHITE : 0x78ffffffu, 5);
        fmt(n, sizeof n, "%d%%", pct);
        words(n, X1 - 54, y, 50, 17, on ? WHITE : SOFT, RIGHT, on ? BOLD : PLAIN);
    }
}
static void genres_screen(void) {
    char n[40];
    int px = 36;
    label("Your Top Genres", 58);
    if (!R.ngenre) return;
    while (px > 24 && text_w(G.name[R.genre[0]], px, BOLD) > 340) px -= 6;
    mid(G.name[R.genre[0]], 91, px, WHITE, BOLD);
    plays_text(n, sizeof n, R.genre_plays[0]);
    fmt(n + slen(n), sizeof n - slen(n), " \xc2\xb7 your #1");
    sub(n, 124);
    name_panel((int)R.ngenre);
    for (int i = 1; i < (int)R.ngenre; ++i) name_rank(i, G.name[R.genre[i]], R.genre_plays[i]);
}
static void albums_screen(void) {
    int rows = (int)R.nalbum;
    label("Your Top Albums", 58);
    if (rows) glass(X0, 72, X1, 72 + 44 * rows, 22);
    for (int i = 0; i < rows; ++i) {
        const album_t *a = &L.album[R.album[i]];
        cover_rank(i, a->artist, a->name, a->name, R.album_plays[i]);
    }
}
static void new_screen(void) {
    char n[24], hero[48], s[72];
    if (R.knows_new) {
        label("You Found", 58);
        fmt(hero, sizeof hero, R.new_artists == 1 ? "1 New Artist" : "%u New Artists", R.new_artists);
        count_text(n, sizeof n, R.new_songs);
        fmt(s, sizeof s, R.new_songs == 1 ? "and 1 song you\xe2\x80\x99""d never played" : "and %s songs you\xe2\x80\x99""d never played", n);
    } else {
        label("You Played", 58);
        count_text(n, sizeof n, R.songs);
        fmt(hero, sizeof hero, R.songs == 1 ? "1 Song" : "%s Songs", n);
        fmt(s, sizeof s, R.artists == 1 ? "by 1 artist" : "by %u artists", R.artists);
    }
    mid(hero, 91, 36, WHITE, BOLD);
    sub(s, 124);
    line(88, 159, 199);
    label("Your Longest Streak", 194);
    fmt(hero, sizeof hero, R.streak == 1 ? "1 Day" : "%u Days", R.streak);
    int w = text_w(hero, 36, BOLD), x = MID - (19 + 8 + w) / 2; /* the bolt and the days, centred as one */
    art(ART_BOLT, x, 227 - 14);
    words(hero, x + 19 + 8, 227, w + 4, 36, WHITE, LEFT, BOLD);
    if (R.streak < 2) fmt(s, sizeof s, "Play music two days in a row to start.");
    else if (R.kind == 0) fmt(s, sizeof s, "of music in a row");
    else fmt(s, sizeof s, "of music in a row, in %s", R.streak_month);
    sub(s, 260);
}
static void summary_screen(void) {
    char n[24], s[64];
    int tx = X0 + 94, tw = X1 - tx, c1 = X0 + 14, c2 = 194;
    if (R.ntop) song_cover(R.top[0], X0, 48, 80);
    words(R.mine, tx, 56, tw, 17, SOFT, LEFT, BOLD);
    count_text(n, sizeof n, R.minutes);
    int w = words(n, tx, 84, tw, 30, WHITE, LEFT, BOLD);
    words(R.minutes == 1 ? "minute" : "minutes", tx + w + 7, 88, tw - w - 7, 17, SOFT, LEFT, PLAIN);
    if (R.ngenre) {
        fmt(s, sizeof s, "Mostly %s", G.name[R.genre[0]]);
        words(s, tx, 114, tw, 17, SOFT, LEFT, PLAIN);
    }
    glass(X0, 138, X1, 292, 22);
    words("Top Artists", c1, 156, 140, 17, SOFT, LEFT, BOLD);
    words("Top Songs", c2, 156, 140, 17, SOFT, LEFT, BOLD);
    for (int i = 0; i < 5; ++i) {
        int y = 180 + 23 * i;
        fmt(n, sizeof n, "%d", i + 1);
        if (i < (int)R.nartist) {
            words(n, c1, y, 12, 15, SOFT, LEFT, PLAIN);
            words(L.artist[R.artist[i].id].name, c1 + 17, y, c2 - 10 - (c1 + 17), 15, WHITE, LEFT, BOLD);
        }
        if (i < (int)R.ntop) {
            words(n, c2, y, 12, 15, SOFT, LEFT, PLAIN);
            words(L.song[R.top[i]].title, c2 + 17, y, X1 - 14 - (c2 + 17), 15, WHITE, LEFT, BOLD);
        }
    }
}

/* ---- what is on screen ---- */
enum { EMPTY, PICK, SHOW, SAVED, VIEW, LOADING };
#define LIST_MAX 60
typedef struct {
    int art;
    char title[40], detail[64];
    u32 when; /* a saved Recap's: written last */
} row_t;
static struct {
    int mode, screen, end_sel, dirty, quit;
    int wheel;
    u32 wheel_ms;
    int touch_x, touch_y, touching;  /* where the finger went down, for a swipe */
    int save_at, saved, save_failed; /* the screens' pictures */
    u32 seconds[4];                  /* each time's listening, for the list */
    char title[4][28];
    const char *app_dir;
    row_t row[LIST_MAX]; /* the list: the times, or the saved Recaps */
    int nrow, sel, top, pick_sel, saved_from;
    int lit, moving; /* the lit block, 1/256 px under the first row, on its way to the row selected */
    u32 lit_ms, minute;
    char pic[16][64]; /* a saved Recap's pictures */
    int npic, at_pic, pic_top;
    char toast[40];
    u32 toast_ms;
} U;
static const char *const end_rows[] = { "Watch Again", "View Saved Stats", "Pick Another Time", "Close" };
#define END_ROWS 4
#define BTN_Y 117
#define BTN_H 40
#define BTN_STEP 45
#define ROW_H 56
#define ROWS 5 /* on show */

static void toast(const char *s) { fmt(U.toast, sizeof U.toast, "%s", s), U.toast_ms = p_ms(), U.dirty = 1; }
static void draw_toast(void) {
    if (!U.toast[0]) return;
    int light = S.light && U.mode != SHOW, half = text_w(U.toast, 17, BOLD) / 2 + 22;
    box(MID - half - 1, 257, 2 * half + 2, 42, light ? 0x30000000u : 0x40ffffffu, 21);
    box(MID - half, 258, 2 * half, 40, light ? 0xfff2f3f5u : 0xff3b3d42u, 20);
    mid(U.toast, 278, 17, light ? 0xff111214u : WHITE, BOLD);
}
/* The lit block goes from row to row: 63% of the way in 60 ms, never more than a row behind. The
 * row selected is so at once: Centre never waits for it. */
static int step_of(void) { return U.mode == SHOW ? BTN_STEP : ROW_H; }
static int sel_of(void) { return U.mode == SHOW ? U.end_sel : U.sel; }
static void lit_there(void) { U.lit = step_of() * sel_of() * 256, U.moving = 0; }
static void lit_go(void) {
    int step = step_of() * 256, to = step * sel_of();
    if (U.lit < to - step) U.lit = to - step;
    if (U.lit > to + step) U.lit = to + step;
    if (!U.moving) U.moving = 1, U.lit_ms = p_ms();
    U.dirty = 1;
}
static void lit_step(void) {
    if (!U.moving) return;
    u32 now = p_ms(), dt = now - U.lit_ms;
    int to = step_of() * 256 * sel_of(), left = to - U.lit;
    U.lit_ms = now;
    if (dt > 200 || (left < 128 && left > -128)) lit_there();
    else U.lit += left * (int)dt / (int)(dt + 60);
    U.dirty = 1;
}
/* a word's colour on row i, of a and b: b as far as the block is over it */
static u32 lit_mix(int i, u32 a, u32 b) {
    int step = step_of(), off = (U.lit + 128) / 256 - step * i, on = step - (off < 0 ? -off : off);
    return 0xff000000u | mix(a & 0xffffff, b & 0xffffff, on > 0 ? on : 0, step);
}
static void end_screen(void) {
    int lit = (U.lit + 128) / 256;
    mid(R.end, 54, 21, WHITE, BOLD);
    if (U.saved) {
        sub("All of your stats have been", 79);
        sub("saved to your SD card.", 100);
    } else
        sub(U.save_failed ? "Couldn\xe2\x80\x99t save your stats." : "Saving your stats to your SD card\xe2\x80\xa6", 89);
    for (int i = 0; i < END_ROWS; ++i)
        if (lit != BTN_STEP * i) glass(X0, BTN_Y + BTN_STEP * i, X1, BTN_Y + BTN_STEP * i + BTN_H, 12);
    look(X0, BTN_Y + lit, X1 - X0, BTN_H, 12, LIT_WHITE);
    for (int i = 0; i < END_ROWS; ++i)
        words(end_rows[i], X0 + 18, BTN_Y + BTN_STEP * i + BTN_H / 2, X1 - X0 - 36, 19, lit_mix(i, 0xffffff, 0x111214), LEFT, BOLD);
}
/* a screen with nothing to say is passed by: no genres known, or no album names */
static int shown(int k) { return k == S_GENRES ? R.ngenre > 0 : k == S_ALBUMS ? R.nalbum > 0 : 1; }
static void draw_show(int screen) {
    static void (*const draw[SCREENS])(void) = { open_screen,   time_screen,   song_screen, songs_screen,   artists_screen, clock_screen,
                                                 genres_screen, albums_screen, new_screen,  summary_screen, end_screen };
    screen_back(screen);
    copy(cv, back, sizeof back);
    draw[screen]();
    /* where you are; the start and the end, which the wheel doesn't leave, have none */
    int dots = 0, x = 184;
    for (int k = 1; k < S_END; ++k) dots += shown(k);
    for (int k = 1; screen && screen != S_END && k < S_END; ++k) {
        if (!shown(k)) continue;
        box(x - (dots - 1) * 6, 304, 6, 6, k == screen ? WHITE : 0x78ffffffu, 3);
        x += 12;
    }
}
static void ground(void) {
    static const stops_t page[] = { { 3, { 0, 40, 100 }, { 0x17181c, 0x121316, 0x0d0e10 } },
                                    { 3, { 0, 60, 100 }, { 0xffffff, 0xffffff, 0xf6f7f9 } } };
    for (int y = 0; y < H; ++y) {
        u32 c = stop_at(&page[S.light], y, H);
        for (int x = 0; x < W; ++x) cv[y * W + x] = c;
    }
}
static void draw_list(const char *title) {
    ground();
    look(14, 38 + (U.lit + 128) / 256 - ROW_H * U.top, 347, ROW_H, 12, LIT);
    for (int i = U.top; i < U.nrow && i < U.top + ROWS; ++i) {
        int y = 38 + ROW_H * (i - U.top);
        art(U.row[i].art, 20, y + 2);
        words_at(U.row[i].title, 80, y + 17, 270, 19, lit_mix(i, INK, 0xffffff), LEFT, BOLD);
        words_at(U.row[i].detail, 80, y + 40, 270, 17, lit_mix(i, INK2, 0xffffff), LEFT, PLAIN);
    }
    bar(title, INK);
}
static void draw_message(const char *title, int picture, const char *what, const char *how, const char *more) {
    ground();
    bar(title, INK);
    art(picture, MID - ART_PX / 2, 92);
    mid(what, 172, 21, INK, BOLD);
    mid(how, 200, 17, INK2, PLAIN);
    if (more) mid(more, 222, 17, INK2, PLAIN);
}
static u32 pic[W * H]; /* the saved picture on show */
static void draw(void) {
    if (U.mode == SHOW) draw_show(U.screen), bar("Recap", WHITE);
    else if (U.mode == PICK) draw_list("Recap");
    else if (U.mode == LOADING) ground(), bar("Recap", INK), mid("Loading\xe2\x80\xa6", H / 2, 17, INK2, PLAIN);
    else if (U.mode == SAVED && U.nrow) draw_list("Saved Stats");
    else if (U.mode == SAVED) draw_message("Saved Stats", ART_SAVED, "No Saved Stats Yet", "Watch a Recap to save your stats.", 0);
    else if (U.mode == VIEW) {
        copy(cv, pic, sizeof pic);
        if (U.pic_top) bar(U.row[U.sel].title, WHITE);
    } else if (L.now < CLOCK_SET)
        draw_message("Recap", ART_YEAR, "No Date Set", "Set the date in Settings to track", "your listening.");
    else
        draw_message("Recap", ART_YEAR, "No Listening Yet", "Play some music, then come back.", 0);
    draw_toast();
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
static u32 png_make(const u32 *px, u32 h) { /* W x h */
    static const u8 magic[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
    u8 *p = png, *t;
    u32 raw = (W * 3 + 1) * h, a = 1, b = 0;
    copy(p, magic, 8), p += 8;
    t = (p = chunk(p, "IHDR", 13)) - 4;
    p = put32(put32(p, W), h);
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
static int png_write(const u32 *px, u32 h, const char *path) {
    char tmp[400];
    u32 n = png_make(px, h);
    fmt(tmp, sizeof tmp, "%s.tmp", path);
    long fd = p_open(tmp, 1);
    if (fd < 0) return 0;
    u32 put = 0;
    for (long k; put < n && (k = p_write(fd, png + put, n - put)) > 0;) put += (u32)k;
    p_close(fd);
    return put == n && !p_rename(tmp, path);
}
/* One of Recap's own pictures back into pic: only as png_make writes them. A picture without the
 * top line's rows has them filled with its first row, the blur going on. */
static int png_read(const char *path) {
    long fd = p_open(path, 0);
    u32 n = 0;
    if (fd < 0) return 0;
    for (long k; n < sizeof png && (k = p_read(fd, png + n, sizeof png - n)) > 0;) n += (u32)k;
    p_close(fd);
    if (n < 60 || be32(png) != 0x89504e47u || be32(png + 16) != W || png[24] != 8 || png[25] != 2 || be32(png + 37) != 0x49444154u) return 0;
    u32 h = be32(png + 20), at = 43, left = 0, row_at = 0, y = 0;
    if (h != H && h != H - TOP) return 0;
    u32 *d = pic + (H - h) * W;
    for (u32 raw = (W * 3 + 1) * h, k = 0; k < raw; ++k, --left) {
        if (!left) {
            if (at + 5 > n || png[at] > 1) return 0;
            left = png[at + 1] | (u32)png[at + 2] << 8, at += 5;
            if (!left || at + left > n) return 0;
        }
        u8 v = png[at++];
        if (!row_at) {
            if (v) return 0;
        } else {
            u32 *p = &d[y * W + (row_at - 1) / 3];
            *p = *p << 8 | v;
        }
        if (++row_at == W * 3 + 1) row_at = 0, ++y;
    }
    for (int i = 0; i < W * H; ++i) pic[i] &= 0xffffff;
    U.pic_top = (int)(H - h);
    for (int j = 0; j < U.pic_top; ++j) copy(pic + j * W, d, W * 4);
    return 1;
}
static const char *const files[] = { "01 Recap",           "02 Minutes",    "03 Top Song",   "04 Top Songs", "05 Top Artists",
                                     "06 When You Listen", "07 Top Genres", "08 Top Albums", "09 New Finds", "10 Summary" };
static int there(const char *path) {
    long fd = p_open(path, 0);
    if (fd >= 0) p_close(fd);
    return fd >= 0;
}
/* A folder saved before genres had a screen (1.0.2; the year's is written again all year): its last
 * three pictures take their new names, to be written over, or it would show both. */
static void files_moved(void) {
    static const char *const old[][2] = { { "09 Summary", "10 Summary" }, { "08 New Finds", "09 New Finds" }, { "07 Top Albums", "08 Top Albums" } };
    char from[340], to[340];
    for (int i = 0; i < 3; ++i) {
        fmt(from, sizeof from, "%s/userdata/%s/%s.png", U.app_dir, R.dir, old[i][0]);
        fmt(to, sizeof to, "%s/userdata/%s/%s.png", U.app_dir, R.dir, old[i][1]);
        if (there(from) && !there(to)) p_rename(from, to);
    }
}
/* one screen a call, drawn off the screen and written under <app>/userdata/<time>/ */
static void save_step(void) {
    char path[340];
    if (U.mode != SHOW || U.saved || U.save_failed) return;
    if (!U.save_at) {
        fmt(path, sizeof path, "%s/userdata", U.app_dir);
        p_mkdir(path);
        fmt(path, sizeof path, "%s/userdata/%s", U.app_dir, R.dir);
        p_mkdir(path);
        files_moved();
    }
    fmt(path, sizeof path, "%s/userdata/%s/%s.png", U.app_dir, R.dir, files[U.save_at]);
    cv = canvas_b;
    draw_show(U.save_at);
    cv = canvas_a;
    if (!png_write(canvas_b + TOP * W, H - TOP, path)) U.save_failed = 1;
    do ++U.save_at;
    while (U.save_at < S_END && !shown(U.save_at));
    if (U.save_at >= S_END && !U.save_failed) U.saved = 1;
    if ((U.saved || U.save_failed) && U.screen == S_END) U.dirty = 1;
}

/* ---- moving about ---- */
static void pick_open(void) {
    static const char *const names[] = { "Last 7 Days", "Last 30 Days", "Last 3 Months" };
    U.mode = PICK, U.dirty = 1, U.nrow = 5, U.top = 0, U.sel = U.pick_sel;
    for (int k = 0; k < 4; ++k) {
        u32 secs = U.seconds[k], hours = (secs + 1800) / 3600;
        const char *unit = secs < 3600 ? (secs / 60 == 1 ? "minute" : "minutes") : hours == 1 ? "hour" : "hours";
        char h[16];
        count_text(h, sizeof h, secs < 3600 ? secs / 60 : hours);
        U.row[k].art = ART_7 + k;
        fmt(U.row[k].title, sizeof U.row[k].title, "%s", k == 3 ? U.title[3] : names[k]);
        fmt(U.row[k].detail, sizeof U.row[k].detail, "%s \xc2\xb7 %s %s", k == 3 ? "Your whole year" : U.title[k], h, unit);
    }
    U.row[4].art = ART_SAVED;
    fmt(U.row[4].title, sizeof U.row[4].title, "Saved Stats");
    fmt(U.row[4].detail, sizeof U.row[4].detail, "From Recaps you watched");
    lit_there();
}
static int is_png(const char *s) {
    unsigned n = slen(s);
    return s[0] != '.' && n > 4 && n < sizeof U.pic[0] && seq_nocase(s + n - 4, ".png");
}
static void pic_found(const char *name) {
    if (!is_png(name) || U.npic >= 16) return;
    int k = U.npic++; /* in their names' order */
    for (; k; --k) {
        const char *a = U.pic[k - 1], *b = name;
        while (*a && *a == *b) ++a, ++b;
        if ((u8)*a <= (u8)*b) break;
        copy(U.pic[k], U.pic[k - 1], sizeof U.pic[0]);
    }
    fmt(U.pic[k], sizeof U.pic[0], "%s", name);
}
static void saved_found(const char *name) {
    if (name[0] == '.' || slen(name) >= sizeof U.row[0].title || U.nrow >= LIST_MAX) return;
    char path[340];
    fmt(path, sizeof path, "%s/userdata/%s", U.app_dir, name);
    row_t r = { .art = name[0] == 'W' ? ART_7 : name[0] == 'M' ? ART_30 : name[0] == '3' ? ART_90 : ART_YEAR };
    r.when = p_mtime(path);
    fmt(r.title, sizeof r.title, "%s", name);
    int k = U.nrow++; /* the newest first */
    for (; k && U.row[k - 1].when < r.when; --k) copy(&U.row[k], &U.row[k - 1], sizeof r);
    copy(&U.row[k], &r, sizeof r);
}
static void saved_open(int from) {
    char path[340];
    if (U.mode == PICK) U.pick_sel = U.sel;
    U.mode = SAVED, U.saved_from = from, U.dirty = 1, U.nrow = U.sel = U.top = 0;
    fmt(path, sizeof path, "%s/userdata", U.app_dir);
    p_dir(path, saved_found);
    int kept = 0;
    for (int k = 0; k < U.nrow; ++k) { /* a folder with no picture in it is no Recap */
        fmt(path, sizeof path, "%s/userdata/%s", U.app_dir, U.row[k].title);
        U.npic = 0;
        p_dir(path, pic_found);
        if (!U.npic) continue;
        if (kept != k) copy(&U.row[kept], &U.row[k], sizeof U.row[k]);
        fmt(U.row[kept].detail, sizeof U.row[kept].detail, U.npic == 1 ? "1 picture" : "%d pictures", U.npic);
        ++kept;
    }
    U.nrow = kept;
    lit_there();
}
static int pic_open(int k) {
    char path[340];
    fmt(path, sizeof path, "%s/userdata/%s/%s", U.app_dir, U.row[U.sel].title, U.pic[k]);
    return png_read(path);
}
static void pic_go(int d) { /* the next picture that can be shown */
    for (int k = U.at_pic + d; k >= 0 && k < U.npic; k += d)
        if (pic_open(k)) {
            U.at_pic = k, U.dirty = 1;
            return;
        }
    pic_open(U.at_pic);
}
static void view_open(void) {
    char path[340];
    if (U.sel >= U.nrow) return;
    fmt(path, sizeof path, "%s/userdata/%s", U.app_dir, U.row[U.sel].title);
    U.npic = 0;
    p_dir(path, pic_found);
    for (int k = 0; k < U.npic; ++k)
        if (pic_open(k)) {
            U.at_pic = k, U.mode = VIEW, U.dirty = 1;
            return;
        }
    toast("Couldn\xe2\x80\x99t Open the Pictures");
}
static void show_open(int kind) {
    U.pick_sel = kind;
    window(kind);
    if (U.seconds[kind]) load_genres(), compute();
    if (!U.seconds[kind] || !R.plays) {
        toast("No Plays in This Period");
        return;
    }
    plan_backs();
    U.mode = SHOW, U.screen = 0, U.end_sel = 0, U.dirty = 1;
    U.save_at = U.saved = U.save_failed = 0;
    lit_there();
}
static void begin(void) { /* what the first picture needs */
    tz_init();
    L.now = p_now();
    settings_read();
    U.mode = LOADING;
}
static void start(void) {
    load_log();
    U.mode = EMPTY, U.dirty = 1;
    if (L.now < CLOCK_SET || !L.nlisten) return;
    for (int k = 0; k < 4; ++k) {
        window(k);
        U.seconds[k] = window_seconds();
        fmt(U.title[k], sizeof U.title[k], "%s", R.title);
    }
    U.pick_sel = 0;
    pick_open();
}
static void go(int d) { /* the next screen with something to say, or the one before; nothing goes back to the start */
    int k = U.screen + d;
    while (k > 0 && k < S_END && !shown(k)) k += d;
    if (k < 1 || k > S_END) return;
    U.screen = k, U.end_sel = 0, U.dirty = 1;
    lit_there();
}
static void step(int d) { /* the wheel, a step on or back */
    if (U.mode == PICK || U.mode == SAVED) {
        if (U.sel + d < 0 || U.sel + d >= U.nrow) return;
        U.sel += d;
        if (U.sel < U.top) U.top = U.sel;
        if (U.sel >= U.top + ROWS) U.top = U.sel - ROWS + 1;
        lit_go();
    } else if (U.mode == VIEW)
        pic_go(d);
    else if (U.mode == SHOW && U.screen == S_END) { /* the end holds: only Watch Again goes back */
        if (U.end_sel + d >= 0 && U.end_sel + d < END_ROWS) U.end_sel += d, lit_go();
    } else if (U.mode == SHOW && U.screen) /* the start holds too: Centre, or a tap on its line, goes on */
        go(d);
}
static void press(void) { /* Centre */
    U.dirty = 1;
    if (U.mode == EMPTY) U.quit = 1;
    else if (U.mode == PICK && U.sel == 4) saved_open(PICK);
    else if (U.mode == PICK) show_open(U.sel);
    else if (U.mode == SAVED) view_open();
    else if (U.mode == VIEW) pic_go(1);
    else if (U.screen < S_END) go(1);
    else if (U.end_sel == 0) U.screen = 0;
    else if (U.end_sel == 1 && U.saved) saved_open(SHOW);
    else if (U.end_sel == 1) toast(U.save_failed ? "Couldn\xe2\x80\x99t Save Your Stats" : "Saving in Progress");
    else if (U.end_sel == 2) pick_open();
    else U.quit = 1;
}
static void back_out(void) { /* Return */
    U.toast[0] = 0, U.dirty = 1;
    if (U.mode == VIEW) U.mode = SAVED;
    else if (U.mode == SAVED && U.saved_from == SHOW) U.mode = SHOW, lit_there();
    else if (U.mode == SAVED || U.mode == SHOW) pick_open();
    else U.quit = 1;
}
static void touch_up(int x, int y, int dx, int dy) {
    int side = dx * dx > 40 * 40 && dx * dx > dy * dy, tap = dx * dx + dy * dy <= 20 * 20;
    if (U.mode == PICK || U.mode == SAVED) {
        if (tap && y >= 38 && (y - 38) / ROW_H + U.top < U.nrow) U.sel = (y - 38) / ROW_H + U.top, lit_there(), press();
        else if (!tap && !side) { /* a long list moves under the finger's way */
            int most = U.nrow > ROWS ? U.nrow - ROWS : 0, top = U.top + (dy < 0 ? ROW_H / 2 - dy : -ROW_H / 2 - dy) / ROW_H;
            U.top = top < 0 ? 0 : top > most ? most : top;
            U.sel = U.sel < U.top ? U.top : U.sel >= U.top + ROWS ? U.top + ROWS - 1 : U.sel;
            lit_there(), U.dirty = 1;
        }
    } else if (U.mode == VIEW) {
        if (side) pic_go(dx < 0 ? 1 : -1);
    } else if (U.mode == EMPTY) {
        if (tap) press();
    } else if (!U.screen) { /* a tap on the start's line, a finger's width round it */
        if (tap && x > 60 && x < 315 && y > START_Y - 12 && y < START_Y + 52) go(1);
    } else if (U.screen == S_END) {
        for (int k = 0; tap && k < END_ROWS; ++k)
            if (x >= X0 && x < X1 && y >= BTN_Y + BTN_STEP * k && y < BTN_Y + BTN_STEP * k + BTN_H) {
                U.end_sel = k, lit_there(), press();
                break;
            }
    } else if (side)
        go(dx < 0 ? 1 : -1);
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
        int x = number(&r), y = number(&r);
        if (U.touching) touch_up(x, y, x - U.touch_x, y - U.touch_y);
        U.touching = 0;
    }
}
/* what time does by itself: the block on its way, a message's end, the clock */
static void tick(void) {
    lit_step();
    if (U.toast[0] && p_ms() - U.toast_ms > 2000) U.toast[0] = 0, U.dirty = 1;
    u32 now = p_now();
    if (now / 60 != U.minute) U.minute = now / 60, L.now = now, U.dirty = 1;
}

/* The screen shows 16-bit colour: 32 levels of red and blue, 64 of green. What is left of a 24-bit pixel is
 * dropped, and red, green and blue drop at different rows of a soft gradient, which shows as tinted stripes. So
 * each pixel goes to one of the two levels it lies between, by its place on the screen, as often as it is near
 * it: the eye sees the colour itself. A level of the screen's own stays as it is.
 * The top byte is how solid the pixel is (the screen's pixels are ARGB): always 255, or it can show black. */
static u32 panel_px(u32 c, u32 x, u32 y) {
    u32 f = ((x * 4398 + y * 383) & 0xffff) * 13564 >> 8 & 0xffff; /* of 65536, as many of each on every row */
    u32 rb = (c & 0xff00ff) + (f >> 13) * 0x10001, g = (c & 0xff00) + ((65535 - f) >> 14 << 8);
    u32 o = rb & 0x1000100, q = g & 0x10000; /* past white: white */
    rb |= o - (o >> 8), g |= q - (q >> 8);
    return 0xff000000u | (rb & 0xf800f8) | (g & 0xfc00);
}

#ifdef HOST
/* ---- the computer: every screen as a PNG, for a look without a Q2 ----
 *   recap-host OUT_DIR      with RECAP_ROOT the card's folder, RECAP_NOW the time, TZ the zone,
 *   RECAP_LIBRARY and RECAP_CONFIG the Q2's database.db and config.ini; RECAP_PANEL=1 draws them in the
 *   colours the Q2's screen shows */
#include <dirent.h>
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
static u32 host_ms;
static u32 p_ms(void) { return host_ms; }
static u32 p_mtime(const char *path) {
    struct stat st;
    return stat(path, &st) ? 0 : (u32)st.st_mtime;
}
static void p_dir(const char *path, void (*found)(const char *name)) {
    DIR *d = opendir(path);
    for (struct dirent *e; d && (e = readdir(d));) found(e->d_name);
    if (d) closedir(d);
}
static const char *p_env(const char *name) { return getenv(name); }

static void shot(const char *dir, const char *name) {
    char path[400];
    draw();
    snprintf(path, sizeof path, "%s/%s.png", dir, name);
    for (u32 i = 0; i < W * H; ++i) canvas_b[i] = getenv("RECAP_PANEL") ? panel_px(canvas_a[i], i % W, i / W) : canvas_a[i];
    if (!png_write(canvas_b, H, path)) fprintf(stderr, "could not write %s\n", path);
}
int main(int argc, char **argv) {
    const char *out = argc > 1 ? argv[1] : ".";
    char name[40];
    L.root = getenv("RECAP_ROOT") ? getenv("RECAP_ROOT") : ".";
    L.library = getenv("RECAP_LIBRARY") ? getenv("RECAP_LIBRARY") : "";
    L.config = getenv("RECAP_CONFIG") ? getenv("RECAP_CONFIG") : "";
    U.app_dir = out;
    begin();
    shot(out, "loading");
    start();
    printf("%u listens, %u songs, %u artists, %u albums\n", L.nlisten, L.nsong, L.nartist, L.nalbum);
    if (U.mode == EMPTY) {
        shot(out, "empty");
        U.mode = SAVED, U.nrow = 0;
        shot(out, "empty-saved");
        return 0;
    }
    for (int k = 0; k < 5; ++k) {
        U.sel = k, lit_there();
        snprintf(name, sizeof name, "pick-%d", k);
        shot(out, name);
    }
    for (int k = 0; k < 4; ++k) {
        show_open(k);
        if (U.mode != SHOW) {
            shot(out, "toast");
            continue;
        }
        printf("kind %d: %u plays, %u minutes, %u songs, %u artists, streak %u, %u genres\n", k, R.plays, R.minutes, R.songs, R.artists,
               R.streak, R.ngenre);
        for (int s = 0; s < SCREENS; ++s) {
            if (!shown(s)) continue;
            U.screen = s;
            if (s == S_END)
                while (!U.saved && !U.save_failed) save_step();
            snprintf(name, sizeof name, "k%d-%02d", k, s + 1);
            shot(out, name);
        }
        pick_open();
    }
    saved_open(PICK);
    shot(out, "saved");
    if (U.nrow) press(), pic_go(1), shot(out, "saved-picture"), back_out();
    back_out();
    if (!U.seconds[3]) return 0; /* the year has no story to go through */
    /* the controls, as the Q2 sends them: down to the year, in, through to the end, and out */
    int ok = 1;
#define CHECK(x) \
    do { \
        if (!(x)) ok = 0, printf("line %d: %s\n", __LINE__, #x); \
    } while (0)
    U.sel = 0, lit_there();
    input("w -30", 1000), input("w -60", 1010);
    CHECK(U.mode == PICK && U.sel == 3);
    CHECK(U.moving);
    for (int k = 0; k < 60; ++k) host_ms += 16, lit_step();
    CHECK(!U.moving && U.lit == 3 * ROW_H * 256);
    input("w 28", 2000);
    CHECK(U.sel == 2);
    input("w -28", 2050), input("k d 218", 2100);
    CHECK(U.mode == SHOW && U.screen == 0);
    input("w -28", 2110), input("t d 300 150", 2120), input("t u 80 160", 2130); /* the start holds */
    CHECK(U.screen == 0);
    input("t d 180 250", 2140), input("t u 180 250", 2150); /* a tap on its line */
    CHECK(U.screen == 1);
    input("t d 80 150", 2160), input("t u 300 140", 2170); /* swipe right: nothing goes back to the start */
    CHECK(U.screen == 1);
    input("t d 300 150", 2180), input("t u 80 160", 2190); /* swipe left: on */
    CHECK(U.screen == 2);
    input("w 28", 2500);
    CHECK(U.screen == 1);
    for (int s = 0; s < SCREENS; ++s)
        if (U.screen < S_END) input("k d 218", 2600);
    CHECK(U.screen == S_END);
    input("w -28", 3000);
    CHECK(U.end_sel == 1);
    input("k d 218", 3001); /* still saving */
    CHECK(U.mode == SHOW && U.toast[0]);
    host_ms += 2500, tick();
    CHECK(!U.toast[0]);
    input("w 28", 3010), input("w 28", 3300), input("w 28", 3600); /* back up past the top: the end holds */
    CHECK(U.screen == S_END && U.end_sel == 0);
    input("t d 60 150", 3700), input("t u 300 150", 3710); /* a swipe right on the end: nothing */
    CHECK(U.screen == S_END);
    while (!U.saved && !U.save_failed) save_step();
    input("t d 100 180", 3720), input("t u 100 180", 3730); /* View Saved Stats, in, on, and back out */
    CHECK(U.mode == SAVED && U.nrow > 0);
    input("k d 218", 3740);
    CHECK(U.mode == VIEW && U.at_pic == 0);
    input("w -28", 3750);
    CHECK(U.at_pic == 1);
    input("k u 170", 3760), input("k u 170", 3770);
    CHECK(U.mode == SHOW && U.screen == S_END);
    input("t d 100 130", 3800), input("t u 100 130", 3810); /* a tap on Watch Again */
    CHECK(U.mode == SHOW && U.screen == 0);
    input("k u 170", 3900);
    CHECK(U.mode == PICK && !U.quit);
    input("k u 170", 3910);
    CHECK(U.quit);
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
#define SYS_stat64 4213
#define SYS_getdents64 4219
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
static u32 p_ms(void) {
    long ts[2] = { 0, 0 };
    sc(SYS_clock_gettime, 1, (long)ts, 0, 0, 0, 0); /* CLOCK_MONOTONIC */
    return (u32)ts[0] * 1000u + (u32)ts[1] / 1000000u;
}
static u32 p_mtime(const char *path) {
    u32 st[32] = { 0 }; /* struct stat64: st_mtime at 72 */
    return sc(SYS_stat64, (long)path, (long)st, 0, 0, 0, 0) < 0 ? 0 : st[18];
}
static void p_dir(const char *path, void (*found)(const char *name)) {
    static u32 buf[1024];
    long fd = p_open(path, 0);
    if (fd < 0) return;
    for (long n; (n = sc(SYS_getdents64, fd, (long)buf, sizeof buf, 0, 0, 0)) > 0;)
        for (long at = 0; at < n;) { /* struct linux_dirent64: d_reclen at 16, d_name at 19 */
            const u8 *e = (const u8 *)buf + at;
            u32 len = *(const u16 *)(const void *)(e + 16);
            if (!len) break;
            found((const char *)e + 19);
            at += (long)len;
        }
    p_close(fd);
}
static const char *p_env(const char *name) {
    for (char **e = env; e && *e; ++e) {
        const char *v = *e, *k = name;
        while (*k && *v == *k) ++v, ++k;
        if (!*k && *v == '=') return v + 1;
    }
    return 0;
}

static int fb;
static unsigned var[40], stride, back_page; /* stride: a row of the screen, in pixels */
static u32 *mem;
static void show(void) { /* draw(), onto the page not on show, and that page on show */
    draw();
    /* turned clockwise onto the portrait panel: view (x, y) is panel (H-1-y, x) */
    u32 *page = mem + back_page * stride;
    for (int py = 0; py < W; ++py) {
        u32 *row = page + (unsigned)py * stride;
        const u32 *src = canvas_a + (H - 1) * W + py;
        for (int px = 0; px < H; ++px, src -= W) row[px] = panel_px(*src, (u32)py, (u32)(H - 1 - px));
    }
    var[5] = back_page;
    sc(SYS_ioctl, fb, FBIOPAN_DISPLAY, (long)var, 0, 0, 0);
    back_page = back_page ? 0 : W;
}
int main(int argc, char **argv) {
    static char dir[200];
    unsigned fix[17];
    env = argv + argc + 1; /* the environment, after argv's NULL */
    fb = (int)sc(SYS_open, (long)"/dev/fb0", O_RDWR | O_CLOEXEC, 0, 0, 0, 0);
    if (fb < 0 || sc(SYS_ioctl, fb, FBIOGET_VSCREENINFO, (long)var, 0, 0, 0) ||
        sc(SYS_ioctl, fb, FBIOGET_FSCREENINFO, (long)fix, 0, 0, 0))
        return 1;
    unsigned y0 = var[5];
    stride = fix[11] / 4, back_page = y0 ? 0 : W; /* the player's other page */
    /* the Q2's panel only: 320 x 375 portrait, 32 bpp, red at 16, two pages */
    if (var[0] != H || var[1] != W || var[3] < 2 * W || var[6] != 32 || var[8] != 16 || stride < H || 2 * W * stride * 4 > fix[5])
        return 1;
    mem = (u32 *)sc(SYS_mmap, 0, (long)fix[5], 3, 1, fb, 0); /* RW, MAP_SHARED */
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
    L.root = "/mnt/mmc", L.library = "/mnt/data/database.db", L.config = "/mnt/data/config.ini";
    begin();
    show(); /* a long history takes a moment to read */
    start();
    U.minute = L.now / 60;
    while (!U.quit) {
        int saving = U.mode == SHOW && !U.saved && !U.save_failed && !U.dirty && !U.moving;
        struct {
            int fd;
            short events, revents;
        } p = { sock, 1, 0 };
        sc(SYS_poll, (long)&p, sock >= 0, U.dirty || saving ? 0 : U.moving ? 8 : 1000, 0, 0, 0);
        char msg[64];
        int got = 0;
        for (long n; sock >= 0 && (n = sc(SYS_recv, sock, (long)msg, sizeof msg - 1, MSG_DONTWAIT, 0, 0)) > 0; got = 1)
            msg[n] = 0, input(msg, p_ms());
        if (U.quit) break;
        tick();
        if (!U.dirty) {
            if (saving && !got) save_step();
            else if (!got && U.mode == PICK && !U.moving) load_genres(); /* before they are asked for */
            continue;
        }
        U.dirty = 0;
        show();
    }
    if (var[5] != y0) var[5] = y0, sc(SYS_ioctl, fb, FBIOPAN_DISPLAY, (long)var, 0, 0, 0);
    sc(SYS_unlink, (long)INPUT_SOCK, 0, 0, 0, 0, 0);
    return 0;
}
#endif

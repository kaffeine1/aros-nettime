/*
 * Copyright (c) 2026 Michele Dipace <michele.dipace@kaffeine.net>
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * NetTime: sets the clock of a machine that has none of its own (a
 * Raspberry Pi starts in 1978) from an NTP server, once, and ends.
 *
 *   NetTime SERVERS,ZONE,SECONDS/N,QUIET/S,SAVE/S,SELFTEST/S
 *
 * SERVERS  names or addresses of NTP servers, with commas between them
 *          (pool.ntp.org); they are asked in turn
 * ZONE     the time zone in the POSIX form, "CET-1CEST,M3.5.0,M10.5.0/3";
 *          without it ENV:TZ is read, then the Locale preferences (which
 *          know no summer time), and without those the clock is set to UTC
 * SECONDS  how long to keep trying while the network comes up (60)
 * QUIET    says nothing when all goes well
 * SAVE     also writes the battery-backed clock, as SetClock SAVE does
 * SELFTEST runs the internal tests
 *
 * Returns 0 when the clock is set, 5 when no server answered or the clock
 * could not be set, 10 when the arguments make no sense, 20 when the
 * self-test fails. Built for AROS; on any other system it only says what
 * it would set.
 *
 * The zone code is Amigram's (core/tg_mtproto_probe.c), made stricter: a
 * zone with a summer time it cannot place is refused, not taken as one
 * without summer time.
 */
#include <string.h>

#if defined(__AROS__)
#include <exec/types.h>
#include <exec/libraries.h>
#include <exec/io.h>
#include <exec/ports.h>
#include <devices/timer.h>
#include <dos/dos.h>
#include <dos/rdargs.h>
#include <dos/var.h>
#include <libraries/locale.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/timer.h>
#include <proto/locale.h>
#include <proto/battclock.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <proto/socket.h>
struct Library *SocketBase = NULL;
struct Device *TimerBase = NULL;
struct LocaleBase *LocaleBase = NULL;
struct Library *BattClockBase = NULL;
#else
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#endif

static const char nettime_version[] __attribute__((used)) =
    "$VER: NetTime 1.0 (12.11.2026)";

/* Seconds from 1900 (NTP) to 1970, and from 1970 to 1978 (the Amiga). */
#define NTP_TO_UNIX 2208988800UL
#define UNIX_TO_AMIGA 252460800UL
/* No server is believed before this: 1 January 2026, UTC. */
#define NETTIME_EARLIEST 1767225600UL
/* How long one server gets to answer, and the pause between two rounds. */
#define NETTIME_WAIT_US 3000000LL
#define NETTIME_PAUSE_US 2000000LL

typedef unsigned long long nettime_u64;

typedef struct tg_tz_rule {
    int month; /* 1..12 */
    int week;  /* 1..5, 5 = the last */
    int day;   /* 0 = Sunday */
    long time; /* seconds after midnight, local time of before the change */
} tg_tz_rule;

typedef struct tg_tz {
    long std_east; /* seconds east of UTC, standard time */
    long dst_east; /* ...in summer time */
    int has_dst;
    tg_tz_rule start;
    tg_tz_rule end;
} tg_tz;

/* [+|-]hh[:mm[:ss]] -> seconds; the sign as written. 0 = not a time. */
static int tg_tz_read_time(const char **p, long *out)
{
    const char *s = *p;
    long v[3];
    long sign = 1L;
    int n = 0;

    v[0] = v[1] = v[2] = 0L;
    if (*s == '+' || *s == '-') {
        sign = *s == '-' ? -1L : 1L;
        ++s;
    }
    if (*s < '0' || *s > '9') {
        return 0;
    }
    while (n < 3) {
        long x = 0L;
        int digits = 0;

        while (*s >= '0' && *s <= '9' && digits < 3) {
            x = x * 10L + (long)(*s - '0');
            ++s;
            ++digits;
        }
        if (digits == 0) {
            return 0;
        }
        v[n++] = x;
        if (*s != ':') {
            break;
        }
        ++s;
    }
    if (v[0] > 167L || v[1] > 59L || v[2] > 59L) {
        return 0;
    }
    *out = sign * (v[0] * 3600L + v[1] * 60L + v[2]);
    *p = s;
    return 1;
}

/* A zone name: three or more letters, or anything between < and >. */
static int tg_tz_skip_name(const char **p)
{
    const char *s = *p;
    int n = 0;

    if (*s == '<') {
        ++s;
        while (*s != '\0' && *s != '>') {
            ++s;
            ++n;
        }
        if (*s != '>') {
            return 0;
        }
        ++s;
    } else {
        while ((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z')) {
            ++s;
            ++n;
        }
    }
    if (n < 3) {
        return 0;
    }
    *p = s;
    return 1;
}

static int tg_tz_read_rule(const char **p, tg_tz_rule *rule)
{
    const char *s = *p;
    long field[3];
    int k;

    if (*s != 'M') {
        return 0;
    }
    ++s;
    for (k = 0; k < 3; ++k) {
        long x = 0L;
        int digits = 0;

        while (*s >= '0' && *s <= '9' && digits < 2) {
            x = x * 10L + (long)(*s - '0');
            ++s;
            ++digits;
        }
        if (digits == 0 || (k < 2 && *s != '.')) {
            return 0;
        }
        field[k] = x;
        if (k < 2) {
            ++s;
        }
    }
    if (field[0] < 1L || field[0] > 12L || field[1] < 1L || field[1] > 5L ||
        field[2] > 6L) {
        return 0;
    }
    rule->month = (int)field[0];
    rule->week = (int)field[1];
    rule->day = (int)field[2];
    rule->time = 7200L; /* 02:00 unless the string says otherwise */
    if (*s == '/') {
        ++s;
        if (!tg_tz_read_time(&s, &rule->time)) {
            return 0;
        }
    }
    *p = s;
    return 1;
}

/* Only blanks and the end of a line are left. */
static int tg_tz_at_end(const char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') {
        ++s;
    }
    return *s == '\0';
}

/* 1 = the string is a zone this program understands. A summer time with
   no rules, or with rules in a form not read here, is refused: taken as
   no summer time it would put the clock an hour off half the year. */
static int tg_tz_parse(const char *text, tg_tz *tz)
{
    const char *s = text;
    long west;

    if (text == 0 || tz == 0) {
        return 0;
    }
    memset(tz, 0, sizeof(*tz));
    while (*s == ' ' || *s == ':') {
        ++s;
    }
    if (!tg_tz_skip_name(&s) || !tg_tz_read_time(&s, &west) ||
        west > 50400L || west < -50400L) {
        return 0;
    }
    tz->std_east = -west;
    tz->dst_east = tz->std_east + 3600L;
    if (tg_tz_at_end(s)) {
        return 1; /* no summer time */
    }
    if (!tg_tz_skip_name(&s)) {
        return 0;
    }
    if (*s != ',' && !tg_tz_at_end(s)) {
        if (!tg_tz_read_time(&s, &west) || west > 50400L ||
            west < -50400L) {
            return 0;
        }
        tz->dst_east = -west;
    }
    if (*s != ',') {
        return 0;
    }
    ++s;
    if (!tg_tz_read_rule(&s, &tz->start) || *s != ',') {
        return 0;
    }
    ++s;
    if (!tg_tz_read_rule(&s, &tz->end) || !tg_tz_at_end(s)) {
        return 0;
    }
    tz->has_dst = 1;
    return 1;
}

/* Days from 1970-01-01 to the first day of a year, and of a month in it. */
static long tg_tz_days_to_year(long year)
{
    long y = year - 1L;

    return 365L * (year - 1970L) + (y / 4L - 1969L / 4L) -
           (y / 100L - 1969L / 100L) + (y / 400L - 1969L / 400L);
}

static int tg_tz_leap(long year)
{
    return (year % 4L == 0L && year % 100L != 0L) || year % 400L == 0L;
}

/* The instant of a change, in seconds since 1970 of the clock it is
   written in (local, not UTC). */
static long tg_tz_rule_seconds(const tg_tz_rule *rule, long year)
{
    static const int month_days[12] = {31, 28, 31, 30, 31, 30,
                                       31, 31, 30, 31, 30, 31};
    long days = tg_tz_days_to_year(year);
    long first_wday;
    long day;
    int in_month = month_days[rule->month - 1];
    int m;

    for (m = 1; m < rule->month; ++m) {
        days += month_days[m - 1] + (m == 2 && tg_tz_leap(year) ? 1 : 0);
    }
    if (rule->month == 2 && tg_tz_leap(year)) {
        in_month = 29;
    }
    first_wday = (days + 4L) % 7L; /* 1970-01-01 was a Thursday */
    day = (long)rule->day - first_wday;
    if (day < 0L) {
        day += 7L;
    }
    day += 7L * (long)(rule->week - 1);
    while (day >= (long)in_month) {
        day -= 7L; /* week 5 is the last one the month has */
    }
    return (days + day) * 86400L + rule->time;
}

/* Seconds east of UTC at this UTC instant, summer time included. */
static long tg_tz_offset_east(const tg_tz *tz, unsigned long utc)
{
    long year;
    long start;
    long end;
    long now = (long)utc;

    if (tz == 0) {
        return 0L;
    }
    if (!tz->has_dst) {
        return tz->std_east;
    }
    /* The year of the standard-time date: a change never sits so close to
       the new year that the zone's offset moves it into another year. */
    year = 1970L + (now + tz->std_east) / 31556952L;
    while (tg_tz_days_to_year(year + 1L) * 86400L <= now + tz->std_east) {
        ++year;
    }
    while (tg_tz_days_to_year(year) * 86400L > now + tz->std_east) {
        --year;
    }
    /* The start is written in standard time, the end in summer time. */
    start = tg_tz_rule_seconds(&tz->start, year) - tz->std_east;
    end = tg_tz_rule_seconds(&tz->end, year) - tz->dst_east;
    if (start < end) {
        return (now >= start && now < end) ? tz->dst_east : tz->std_east;
    }
    /* South of the equator the summer runs over the new year. */
    return (now >= end && now < start) ? tz->std_east : tz->dst_east;
}

/* A line of output, built a piece at a time; what does not fit is cut. */
typedef struct nettime_text {
    char b[200];
    unsigned int n;
} nettime_text;

static void nettime_add(nettime_text *t, const char *s)
{
    while (*s != '\0' && t->n + 1U < sizeof(t->b)) {
        t->b[t->n++] = *s++;
    }
    t->b[t->n] = '\0';
}

/* A number, with zeros in front up to `width` digits. */
static void nettime_add_num(nettime_text *t, unsigned long v, int width)
{
    char digits[24];
    int n = 0;

    do {
        digits[n++] = (char)('0' + (int)(v % 10UL));
        v /= 10UL;
    } while (v != 0UL && n < (int)sizeof(digits));
    while (n < width && n < (int)sizeof(digits)) {
        digits[n++] = '0';
    }
    while (n > 0 && t->n + 1U < sizeof(t->b)) {
        t->b[t->n++] = digits[--n];
    }
    t->b[t->n] = '\0';
}

/* "UTC+1:00", "UTC-3:30" */
static void nettime_add_offset(nettime_text *t, long east)
{
    unsigned long a = (unsigned long)(east < 0L ? -east : east);

    nettime_add(t, east < 0L ? "UTC-" : "UTC+");
    nettime_add_num(t, a / 3600UL, 1);
    nettime_add(t, ":");
    nettime_add_num(t, a % 3600UL / 60UL, 2);
}

static void nettime_say(const char *s)
{
#if defined(__AROS__)
    PutStr((CONST_STRPTR)s);
#else
    fputs(s, stdout);
#endif
}

/* "a.b.c.d" -> the address in network order. 0 = not such a literal.
   AROSTCP's gethostbyname() must not be given one (it corrupts the socket
   heap on a literal; see Amigram's platforms/aros/tg_platform_aros.c). */
static int nettime_ipv4(const char *text, unsigned char *out)
{
    unsigned long part = 0UL;
    int digits = 0;
    int n = 0;

    for (;; ++text) {
        if (*text >= '0' && *text <= '9') {
            part = part * 10UL + (unsigned long)(*text - '0');
            if (++digits > 3 || part > 255UL) {
                return 0;
            }
        } else if (*text == '.' || *text == '\0') {
            if (digits == 0 || n >= 4) {
                return 0;
            }
            out[n++] = (unsigned char)part;
            part = 0UL;
            digits = 0;
            if (*text == '\0') {
                return n == 4;
            }
        } else {
            return 0;
        }
    }
}

/* 1 = a server can be asked by this name. Digits and dots that are not
   four numbers are refused here, so that they never reach the resolver
   (which might take "1.2.3" for an address, and the trap above with it). */
static int nettime_server_ok(const char *name)
{
    unsigned char addr[4];
    const char *s;

    for (s = name; *s != '\0'; ++s) {
        if ((*s < '0' || *s > '9') && *s != '.') {
            return 1;
        }
    }
    return nettime_ipv4(name, addr);
}

static unsigned long nettime_be32(const unsigned char *p)
{
    return ((unsigned long)p[0] << 24) | ((unsigned long)p[1] << 16) |
           ((unsigned long)p[2] << 8) | (unsigned long)p[3];
}

static nettime_u64 nettime_be64(const unsigned char *p)
{
    return ((nettime_u64)nettime_be32(p) << 32) | nettime_be32(p + 4);
}

/* An NTP timestamp (seconds since 1900 and 2^-32 parts) -> seconds since
   1970 and microseconds. Seconds since 1900 wrap in 2036: below the half,
   it is the next era. Kept in 32 bits on purpose, unsigned long may be
   wider. */
static void nettime_ntp_to_unix(nettime_u64 ts, unsigned long *secs,
                                unsigned long *micros)
{
    *secs = ((unsigned long)(ts >> 32) - NTP_TO_UNIX) & 0xffffffffUL;
    *micros = (unsigned long)(((ts & 0xffffffffULL) * 1000000ULL) >> 32);
}

/* What a server's answer says, checked: 1 = *t2 (when the question came
   in) and *t3 (when the answer left) can be believed. `sent` is the
   transmit field of the question, which an honest answer brings back as
   its originate time. */
static int nettime_read_answer(const unsigned char *ans, long length,
                               const unsigned char *sent, nettime_u64 *t2,
                               nettime_u64 *t3)
{
    unsigned long secs;
    unsigned long micros;
    nettime_u64 r;
    nettime_u64 x;

    if (length < 48L || (ans[0] & 7U) != 4U || /* not a server's answer */
        (ans[0] >> 6) == 3U ||                 /* its clock is not set */
        ans[1] < 1U || ans[1] > 15U ||         /* no stratum to speak of */
        memcmp(ans + 24, sent, 8U) != 0) {     /* not to our question */
        return 0;
    }
    r = nettime_be64(ans + 32);
    x = nettime_be64(ans + 40);
    /* No time, or one that left before it came in, or a second or more
       spent inside the server: the two do not hang together. */
    if ((x >> 32) == 0ULL || x - r > 0x100000000ULL) {
        return 0;
    }
    nettime_ntp_to_unix(x, &secs, &micros);
    if (secs < NETTIME_EARLIEST) {
        return 0; /* a time before this program was written */
    }
    *t2 = r;
    *t3 = x;
    return 1;
}

static void nettime_add_micros(unsigned long *secs, unsigned long *micros,
                               long long add)
{
    nettime_u64 m = (nettime_u64)*micros + (nettime_u64)add;

    *secs += (unsigned long)(m / 1000000ULL);
    *micros = (unsigned long)(m % 1000000ULL);
}

/* The server's time when the answer came in: the transmit time plus half
   of the trip, which is the round trip measured here less the time the
   server held the question. */
static void nettime_compensate(nettime_u64 t2, nettime_u64 t3,
                               long long round_trip_us, unsigned long *secs,
                               unsigned long *micros)
{
    long long held = (long long)(((t3 - t2) * 1000000ULL) >> 32);
    long long trip = round_trip_us - held;

    nettime_ntp_to_unix(t3, secs, micros);
    if (trip > 0LL) {
        nettime_add_micros(secs, micros, trip / 2LL);
    }
}

/* Seconds since 1970 -> the date and the time of day they are. */
static void nettime_civil(unsigned long secs, int *year, int *month,
                          int *day, int *hour, int *minute, int *second)
{
    static const int month_days[12] = {31, 28, 31, 30, 31, 30,
                                       31, 31, 30, 31, 30, 31};
    long days = (long)(secs / 86400UL);
    long rest = (long)(secs % 86400UL);
    long y = 1970L;
    int m = 0;

    while (days >= (tg_tz_leap(y) ? 366L : 365L)) {
        days -= tg_tz_leap(y) ? 366L : 365L;
        ++y;
    }
    while (days >= (long)month_days[m] + (m == 1 && tg_tz_leap(y) ? 1L : 0L)) {
        days -= (long)month_days[m] + (m == 1 && tg_tz_leap(y) ? 1L : 0L);
        ++m;
    }
    *year = (int)y;
    *month = m + 1;
    *day = (int)days + 1;
    *hour = (int)(rest / 3600L);
    *minute = (int)((rest / 60L) % 60L);
    *second = (int)(rest % 60L);
}

#if defined(__AROS__)
static struct MsgPort *nettime_port = NULL;
static struct timerequest *nettime_tr = NULL;

static int nettime_timer_open(void)
{
    nettime_port = CreateMsgPort();
    if (nettime_port == NULL) {
        return 0;
    }
    nettime_tr = (struct timerequest *)CreateIORequest(
        nettime_port, sizeof(struct timerequest));
    if (nettime_tr == NULL) {
        return 0;
    }
    if (OpenDevice((CONST_STRPTR) "timer.device", UNIT_MICROHZ,
                   (struct IORequest *)nettime_tr, 0) != 0) {
        DeleteIORequest((struct IORequest *)nettime_tr);
        nettime_tr = NULL;
        return 0;
    }
    TimerBase = nettime_tr->tr_node.io_Device;
    return 1;
}

static void nettime_timer_close(void)
{
    if (nettime_tr != NULL) {
        CloseDevice((struct IORequest *)nettime_tr);
        DeleteIORequest((struct IORequest *)nettime_tr);
        nettime_tr = NULL;
        TimerBase = NULL;
    }
    if (nettime_port != NULL) {
        DeleteMsgPort(nettime_port);
        nettime_port = NULL;
    }
}
#endif

/* Microseconds from some fixed moment, on a clock that nobody sets. */
static long long nettime_now_us(void)
{
#if defined(__AROS__)
    struct EClockVal ev;
    nettime_u64 ticks;
    nettime_u64 freq = ReadEClock(&ev);

    if (freq == 0ULL) {
        return 0LL;
    }
    ticks = ((nettime_u64)ev.ev_hi << 32) | ev.ev_lo;
    return (long long)(ticks / freq * 1000000ULL +
                       ticks % freq * 1000000ULL / freq);
#else
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000L;
#endif
}

/* 1 = Ctrl-C was pressed (or Break sent) since the last look. */
static int nettime_break(void)
{
#if defined(__AROS__)
    return CheckSignal(SIGBREAKF_CTRL_C) != 0UL;
#else
    return 0;
#endif
}

/* The transmit field of a question: nothing secret, only ours, and
   different every time. Mixed from the clock that runs from boot, so a
   machine that always starts at the same date does not ask the same. */
static unsigned long nettime_seed = 0UL;

static unsigned long nettime_random(void)
{
    nettime_seed ^= (unsigned long)nettime_now_us();
    nettime_seed &= 0xffffffffUL;
    if (nettime_seed == 0UL) {
        nettime_seed = 0x9e3779b9UL;
    }
    nettime_seed ^= (nettime_seed << 13) & 0xffffffffUL;
    nettime_seed ^= nettime_seed >> 17;
    nettime_seed ^= (nettime_seed << 5) & 0xffffffffUL;
    return nettime_seed;
}

static void nettime_close(int sock)
{
#if defined(__AROS__)
    CloseSocket(sock);
#else
    close(sock);
#endif
}

enum { NETTIME_NONE = 0, NETTIME_GOT = 1, NETTIME_STOP = 2 };

/* Asks one server once and gives it three seconds. NETTIME_GOT puts the
   server's time into *secs and *micros and the moment it was read, on
   nettime_now_us()'s clock, into *read_at. */
static int nettime_ask(const char *server, unsigned long *secs,
                       unsigned long *micros, long long *read_at)
{
    struct sockaddr_in to;
    unsigned char ask[48];
    unsigned char ans[128];
    long long sent_at;
    nettime_u64 t2;
    nettime_u64 t3;
    unsigned long a;
    int sock;
    int k;

    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(123);
    if (!nettime_ipv4(server, (unsigned char *)&to.sin_addr.s_addr)) {
#if defined(__AROS__)
        struct hostent *he = gethostbyname((char *)server);

        if (he == 0 || he->h_addr_list == 0 || he->h_addr_list[0] == 0) {
            return NETTIME_NONE;
        }
        memcpy(&to.sin_addr, he->h_addr_list[0], sizeof(to.sin_addr));
#else
        struct addrinfo hints;
        struct addrinfo *found = 0;

        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(server, 0, &hints, &found) != 0 || found == 0) {
            return NETTIME_NONE;
        }
        memcpy(&to.sin_addr,
               &((struct sockaddr_in *)(void *)found->ai_addr)->sin_addr,
               sizeof(to.sin_addr));
        freeaddrinfo(found);
#endif
    }
    /* AROSTCP's resolver answers a name it cannot find with one of these. */
    a = nettime_be32((const unsigned char *)&to.sin_addr.s_addr);
    if (a == 0UL || a == 0xffffffffUL) {
        return NETTIME_NONE;
    }
    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        return NETTIME_NONE;
    }
    memset(ask, 0, sizeof(ask));
    ask[0] = 0x23U; /* no leap warning, version 4, a client */
    for (k = 0; k < 8; k += 4) {
        unsigned long r = nettime_random();

        ask[40 + k] = (unsigned char)(r >> 24);
        ask[41 + k] = (unsigned char)(r >> 16);
        ask[42 + k] = (unsigned char)(r >> 8);
        ask[43 + k] = (unsigned char)r;
    }
    if (connect(sock, (struct sockaddr *)&to, sizeof(to)) != 0) {
        nettime_close(sock);
        return NETTIME_NONE;
    }
    sent_at = nettime_now_us();
    if (send(sock, (char *)ask, sizeof(ask), 0) != (long)sizeof(ask)) {
        nettime_close(sock);
        return NETTIME_NONE;
    }
    /* Anything that is not the answer is let by, until the time is up. */
    for (;;) {
        long long left = NETTIME_WAIT_US - (nettime_now_us() - sent_at);
        struct timeval wait;
        fd_set fds;
        long got;
        int ready;

        if (left <= 0LL) {
            break;
        }
        FD_ZERO(&fds);
        FD_SET(sock, &fds);
        wait.tv_sec = (long)(left / 1000000LL);
        wait.tv_usec = (long)(left % 1000000LL);
#if defined(__AROS__)
        {
            ULONG sigs = SIGBREAKF_CTRL_C;

            ready = WaitSelect(sock + 1, &fds, NULL, NULL, &wait, &sigs);
            if (sigs & SIGBREAKF_CTRL_C) {
                nettime_close(sock);
                return NETTIME_STOP;
            }
        }
#else
        ready = select(sock + 1, &fds, 0, 0, &wait);
#endif
        if (ready <= 0) {
            break;
        }
        got = (long)recv(sock, (char *)ans, sizeof(ans), 0);
        *read_at = nettime_now_us();
        if (nettime_read_answer(ans, got, ask + 40, &t2, &t3)) {
            nettime_close(sock);
            nettime_compensate(t2, t3, *read_at - sent_at, secs, micros);
            return NETTIME_GOT;
        }
        if (got < 0L) {
            break;
        }
    }
    nettime_close(sock);
    return NETTIME_NONE;
}

/* Waits, unless Ctrl-C comes. 0 = it came. */
static int nettime_pause(long long us)
{
#if defined(__AROS__)
    Delay((ULONG)(us / 20000LL)); /* 50 ticks in a second */
#else
    struct timespec ts;

    ts.tv_sec = (time_t)(us / 1000000LL);
    ts.tv_nsec = (long)(us % 1000000LL) * 1000L;
    nanosleep(&ts, 0);
#endif
    return !nettime_break();
}

/* What the system clock is set to: the date, the offset, the outcome. */
static void nettime_report(const char *head, unsigned long local, long east,
                           const char *tail)
{
    nettime_text t;
    int y, mo, d, h, mi, s;

    nettime_civil(local, &y, &mo, &d, &h, &mi, &s);
    t.n = 0U;
    nettime_add(&t, head);
    nettime_add_num(&t, (unsigned long)y, 4);
    nettime_add(&t, "-");
    nettime_add_num(&t, (unsigned long)mo, 2);
    nettime_add(&t, "-");
    nettime_add_num(&t, (unsigned long)d, 2);
    nettime_add(&t, " ");
    nettime_add_num(&t, (unsigned long)h, 2);
    nettime_add(&t, ":");
    nettime_add_num(&t, (unsigned long)mi, 2);
    nettime_add(&t, ":");
    nettime_add_num(&t, (unsigned long)s, 2);
    nettime_add(&t, " (");
    nettime_add_offset(&t, east);
    nettime_add(&t, ")");
    nettime_add(&t, tail);
    nettime_say(t.b);
}

/* The zones, the times and the answers against what is known. 1 = all
   of them hold. */
static int nettime_self_test(void)
{
    static const unsigned char good[48] = {
        0x24, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8,
        0xed, 0x3a, 0xe2, 0x40, 0x7f, 0, 0, 0, /* in at 12:00:00.496 */
        0xed, 0x3a, 0xe2, 0x40, 0x80, 0, 0, 0  /* out at 12:00:00.500 */
    };                                         /* 2026-02-14, UTC */
    static const unsigned char sent[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    unsigned char bad[48];
    unsigned char addr[4];
    nettime_u64 t2 = 0ULL;
    nettime_u64 t3 = 0ULL;
    unsigned long secs = 0UL;
    unsigned long micros = 0UL;
    nettime_text t;
    tg_tz tz;
    int y, mo, d, h, mi, s;
    int ok;

    ok = tg_tz_parse("CET-1CEST,M3.5.0,M10.5.0/3", &tz) && tz.has_dst &&
         tg_tz_offset_east(&tz, 1774745999UL) == 3600L && /* 00:59:59 */
         tg_tz_offset_east(&tz, 1774746000UL) == 7200L && /* 01:00:00 */
         tg_tz_offset_east(&tz, 1792889999UL) == 7200L &&
         tg_tz_offset_east(&tz, 1792890000UL) == 3600L &&
         !tg_tz_parse("nonsense", &tz) &&
         tg_tz_parse("UTC0", &tz) && tg_tz_offset_east(&tz, 1UL) == 0L;
    /* south of the equator, and offsets that are not whole hours */
    ok = ok && tg_tz_parse("NZST-12NZDT,M9.5.0,M4.1.0/3", &tz) &&
         tg_tz_offset_east(&tz, 1768435200UL) == 46800L && /* 15 Jan */
         tg_tz_offset_east(&tz, 1784073600UL) == 43200L && /* 15 Jul */
         tg_tz_parse("<+0330>-3:30", &tz) && tz.std_east == 12600L &&
         tg_tz_parse("IST-5:30", &tz) && tz.std_east == 19800L &&
         tg_tz_parse("CET-1CEST,M3.5.0,M10.5.0/3\n", &tz) && tz.has_dst;
    /* a summer time that cannot be placed, and words after the rules */
    ok = ok && !tg_tz_parse("EST5EDT", &tz) &&
         !tg_tz_parse("CET-1CEST,J60,J300", &tz) &&
         !tg_tz_parse("CET-1CEST,M3.5.0", &tz) &&
         !tg_tz_parse("CET-1CEST,M3.5.0,M10.5.0/3x", &tz) &&
         !tg_tz_parse("CET-1 x", &tz) && !tg_tz_parse(":Europe/Rome", &tz);
    ok = ok && nettime_read_answer(good, 48L, sent, &t2, &t3);
    nettime_ntp_to_unix(t3, &secs, &micros);
    ok = ok && secs == 1771070400UL && micros == 500000UL;
    /* the server held it 3906 us of a 20000 us round trip */
    nettime_compensate(t2, t3, 20000LL, &secs, &micros);
    ok = ok && secs == 1771070400UL && micros == 508047UL;
    nettime_compensate(t2, t3, 1000LL, &secs, &micros);
    ok = ok && secs == 1771070400UL && micros == 500000UL;
    secs = 10UL;
    micros = 999990UL;
    nettime_add_micros(&secs, &micros, 20LL);
    ok = ok && secs == 11UL && micros == 10UL;
    nettime_civil(1771070400UL + 3600UL, &y, &mo, &d, &h, &mi, &s);
    ok = ok && y == 2026 && mo == 2 && d == 14 && h == 13 && mi == 0 &&
         s == 0;
    nettime_civil(1709164800UL, &y, &mo, &d, &h, &mi, &s); /* 29 Feb 2024 */
    ok = ok && y == 2024 && mo == 2 && d == 29 && h == 0;
    nettime_civil(1798761599UL, &y, &mo, &d, &h, &mi, &s); /* 31 Dec 2026 */
    ok = ok && y == 2026 && mo == 12 && d == 31 && h == 23 && s == 59;
    /* answers that are not believed: short, a client's own packet, a
       clock that is not set, no stratum, another question, no time, a
       time before this program, no time in, out before in, and a second
       inside the server */
    ok = ok && !nettime_read_answer(good, 47L, sent, &t2, &t3);
    memcpy(bad, good, 48U);
    bad[0] = 0x23;
    ok = ok && !nettime_read_answer(bad, 48L, sent, &t2, &t3);
    memcpy(bad, good, 48U);
    bad[0] = 0xe4;
    ok = ok && !nettime_read_answer(bad, 48L, sent, &t2, &t3);
    memcpy(bad, good, 48U);
    bad[1] = 0;
    ok = ok && !nettime_read_answer(bad, 48L, sent, &t2, &t3);
    memcpy(bad, good, 48U);
    bad[24] = 9;
    ok = ok && !nettime_read_answer(bad, 48L, sent, &t2, &t3);
    memcpy(bad, good, 48U);
    memset(bad + 40, 0, 4U);
    ok = ok && !nettime_read_answer(bad, 48L, sent, &t2, &t3);
    memset(bad + 32, 0, 4U); /* zero would be read as February 2036 */
    ok = ok && !nettime_read_answer(bad, 48L, sent, &t2, &t3);
    memcpy(bad, good, 48U);
    bad[32] = bad[40] = 0xe0; /* 2019 */
    ok = ok && !nettime_read_answer(bad, 48L, sent, &t2, &t3);
    memcpy(bad, good, 48U);
    memset(bad + 32, 0, 8U);
    ok = ok && !nettime_read_answer(bad, 48L, sent, &t2, &t3);
    memcpy(bad, good, 48U);
    bad[36] = 0x81;
    ok = ok && !nettime_read_answer(bad, 48L, sent, &t2, &t3);
    memcpy(bad, good, 48U);
    bad[35] = 0x3f; /* in one second before out, and a bit more */
    ok = ok && !nettime_read_answer(bad, 48L, sent, &t2, &t3);
    /* after the wrap of 2036 the seconds start again from nothing */
    memcpy(bad, good, 48U);
    bad[32] = bad[40] = 0x10;
    bad[33] = bad[34] = bad[35] = bad[41] = bad[42] = bad[43] = 0;
    ok = ok && nettime_read_answer(bad, 48L, sent, &t2, &t3);
    nettime_ntp_to_unix(t3, &secs, &micros);
    ok = ok && secs == 2354413952UL; /* 0x10000000 + 2^32 - NTP_TO_UNIX */
    ok = ok && nettime_ipv4("192.168.0.1", addr) && addr[0] == 192 &&
         addr[3] == 1 && !nettime_ipv4("pool.ntp.org", addr) &&
         !nettime_ipv4("1.2.3", addr) && !nettime_ipv4("1.2.3.256", addr) &&
         !nettime_ipv4("1.2.3.4.5", addr) && !nettime_ipv4("", addr);
    ok = ok && nettime_server_ok("pool.ntp.org") &&
         nettime_server_ok("10.0.0.1") && nettime_server_ok("1e100.net") &&
         !nettime_server_ok("1.2.3") && !nettime_server_ok("123") &&
         !nettime_server_ok("1.2.3.4.");
    t.n = 0U;
    nettime_add_offset(&t, -1800L);
    nettime_add(&t, " ");
    nettime_add_offset(&t, 20700L);
    nettime_add(&t, " ");
    nettime_add_num(&t, 7UL, 4);
    ok = ok && strcmp(t.b, "UTC-0:30 UTC+5:45 0007") == 0;
    return ok;
}

typedef struct nettime_options {
    char servers[256];
    char zone[128];
    long seconds;
    int quiet;
    int save;
    int self_test;
    int help;
} nettime_options;

static int nettime_copy(char *to, unsigned int size, const char *from)
{
    unsigned int n = (unsigned int)strlen(from);

    if (n >= size) {
        return 0;
    }
    memcpy(to, from, n + 1U);
    return 1;
}

/* 0 = the arguments make no sense, and it has been said. */
static int nettime_options_read(int argc, char **argv, nettime_options *o)
{
    const char *servers = "pool.ntp.org";
    const char *zone = "";
#if defined(__AROS__)
    IPTR args[6] = {0, 0, 0, 0, 0, 0};
    struct RDArgs *rda;
    int ok;

    (void)argc;
    (void)argv;
    rda = ReadArgs((CONST_STRPTR) "SERVERS,ZONE,SECONDS/N,QUIET/S,SAVE/S,"
                                  "SELFTEST/S",
                   (void *)args, NULL);
    if (rda == NULL) {
        PrintFault(IoErr(), (CONST_STRPTR) "NetTime");
        return 0;
    }
    if (args[0] != 0) {
        servers = (const char *)args[0];
    }
    if (args[1] != 0) {
        zone = (const char *)args[1];
    }
    o->seconds = args[2] != 0 ? (long)*(LONG *)args[2] : 60L;
    o->quiet = args[3] != 0;
    o->save = args[4] != 0;
    o->self_test = args[5] != 0;
    ok = nettime_copy(o->servers, sizeof(o->servers), servers) &&
         nettime_copy(o->zone, sizeof(o->zone), zone);
    FreeArgs(rda);
    if (!ok) {
        nettime_say("NetTime: an argument is too long\n");
        return 0;
    }
#else
    int positional = 0;
    int k;

    o->seconds = 60L;
    for (k = 1; k < argc; ++k) {
        const char *a = argv[k];

        if (strcmp(a, "?") == 0 || a[0] == '-') {
            nettime_say("NetTime SERVERS,ZONE,SECONDS/N,QUIET/S,SAVE/S,"
                        "SELFTEST/S\n");
            o->help = 1;
            return 1;
        } else if (strcasecmp(a, "QUIET") == 0) {
            o->quiet = 1;
        } else if (strcasecmp(a, "SAVE") == 0) {
            o->save = 1;
        } else if (strcasecmp(a, "SELFTEST") == 0) {
            o->self_test = 1;
        } else if (positional == 0) {
            servers = a;
            ++positional;
        } else if (positional == 1) {
            zone = a;
            ++positional;
        } else if (positional == 2) {
            char *end;

            o->seconds = strtol(a, &end, 10);
            if (*a == '\0' || *end != '\0') {
                nettime_say("NetTime: SECONDS is not a number\n");
                return 0;
            }
            ++positional;
        } else {
            nettime_say("NetTime: too many arguments\n");
            return 0;
        }
    }
    if (!nettime_copy(o->servers, sizeof(o->servers), servers) ||
        !nettime_copy(o->zone, sizeof(o->zone), zone)) {
        nettime_say("NetTime: an argument is too long\n");
        return 0;
    }
#endif
    if (o->seconds < 0L || o->seconds > 3600L) {
        nettime_say("NetTime: SECONDS goes from 0 to 3600\n");
        return 0;
    }
    return 1;
}

/* ENV:TZ (or TZ in the shell), into `zone`. 1 = there is one. */
static int nettime_env_zone(char *zone, unsigned int size)
{
#if defined(__AROS__)
    LONG n = GetVar((CONST_STRPTR) "TZ", (STRPTR)zone, (LONG)size, 0);

    return n > 0L;
#else
    const char *z = getenv("TZ");

    return z != 0 && z[0] != '\0' && nettime_copy(zone, size, z);
#endif
}

/* Every server named can be asked. 0 = one cannot, and it has been said. */
static int nettime_servers_check(const nettime_options *o)
{
    char list[256];
    char *server;
    char *next;
    int any = 0;

    memcpy(list, o->servers, sizeof(list));
    for (server = list; server != 0; server = next) {
        next = strchr(server, ',');
        if (next != 0) {
            *next++ = '\0';
        }
        if (server[0] == '\0') {
            continue;
        }
        if (!nettime_server_ok(server)) {
            nettime_text t;

            t.n = 0U;
            nettime_add(&t, "NetTime: \"");
            nettime_add(&t, server);
            nettime_add(&t, "\" is not an address\n");
            nettime_say(t.b);
            return 0;
        }
        any = 1;
    }
    if (!any) {
        nettime_say("NetTime: no server given\n");
    }
    return any;
}

/* Every server in turn, round after round, until one answers, the time
   is up or Ctrl-C comes. A round always ends unless Ctrl-C comes. */
static int nettime_poll(const nettime_options *o, unsigned long *secs,
                        unsigned long *micros, long long *read_at)
{
    long long deadline = nettime_now_us() + (long long)o->seconds * 1000000LL;
    int first = 1;

    for (;;) {
        long long left;

#if defined(__AROS__)
        /* Not there until the stack is up: tried again every round. */
        if (SocketBase == NULL) {
            SocketBase = OpenLibrary((CONST_STRPTR) "bsdsocket.library", 3);
        }
        if (SocketBase != NULL)
#endif
        {
            char list[256];
            char *server;
            char *next;

            memcpy(list, o->servers, sizeof(list));
            for (server = list; server != 0; server = next) {
                int r;

                next = strchr(server, ',');
                if (next != 0) {
                    *next++ = '\0';
                }
                if (server[0] == '\0') {
                    continue;
                }
                if (nettime_break()) {
                    return NETTIME_STOP;
                }
                if (!first && nettime_now_us() >= deadline) {
                    return NETTIME_NONE;
                }
                r = nettime_ask(server, secs, micros, read_at);
                if (r != NETTIME_NONE) {
                    return r;
                }
            }
        }
        first = 0;
        left = deadline - nettime_now_us();
        if (left <= 0LL) {
            return NETTIME_NONE;
        }
        if (!nettime_pause(left < NETTIME_PAUSE_US ? left
                                                   : NETTIME_PAUSE_US)) {
            return NETTIME_STOP;
        }
    }
}

int main(int argc, char **argv)
{
    static nettime_options o;
    unsigned long secs = 0UL;
    unsigned long micros = 0UL;
    unsigned long local;
    long long read_at = 0LL;
    long east;
    tg_tz tz;
    int from_locale = 0;
    int gmt_clock = 0;
    int rc = 0;
    int r;

    if (!nettime_options_read(argc, argv, &o)) {
        return 10;
    }
    if (o.help) {
        return 0;
    }
    if (o.self_test) {
        int ok = nettime_self_test();

        nettime_say(ok ? "NetTime: self-test ok\n"
                       : "NetTime: self-test FAILED\n");
        return ok ? 0 : 20;
    }
    if (!nettime_servers_check(&o)) {
        return 10;
    }
    if (o.zone[0] == '\0' &&
        !nettime_env_zone(o.zone, (unsigned int)sizeof(o.zone))) {
        o.zone[0] = '\0';
    }
    memset(&tz, 0, sizeof(tz));
#if defined(__AROS__)
    LocaleBase = (struct LocaleBase *)OpenLibrary(
        (CONST_STRPTR) "locale.library", 38);
    if (LocaleBase != NULL) {
        struct Locale *loc = OpenLocale(NULL);

        if (loc != NULL) {
            gmt_clock = (loc->loc_Flags & LOCF_GMT_CLOCK) != 0UL;
            if (o.zone[0] == '\0') {
                /* minutes west of Greenwich, and no summer time */
                tz.std_east = tz.dst_east = -(long)loc->loc_GMTOffset * 60L;
                from_locale = 1;
            }
            CloseLocale(loc);
        }
        CloseLibrary((struct Library *)LocaleBase);
        LocaleBase = NULL;
    }
#endif
    if (!from_locale) {
        if (o.zone[0] == '\0') {
            memcpy(o.zone, "UTC0", 5U);
        }
        if (!tg_tz_parse(o.zone, &tz)) {
            nettime_text t;

            t.n = 0U;
            nettime_add(&t, "NetTime: \"");
            nettime_add(&t, o.zone);
            nettime_add(&t, "\" is not a zone I can read; the form is "
                            "CET-1CEST,M3.5.0,M10.5.0/3\n");
            nettime_say(t.b);
            return 10;
        }
    }
    if (from_locale && !o.quiet) {
        nettime_text t;

        t.n = 0U;
        nettime_add(&t, "NetTime: no zone given, the Locale preferences "
                        "say ");
        nettime_add_offset(&t, tz.std_east);
        nettime_add(&t, ", with no summer time\n");
        nettime_say(t.b);
    }
#if defined(__AROS__)
    if (!nettime_timer_open()) {
        nettime_timer_close();
        nettime_say("NetTime: timer.device cannot be opened\n");
        return 5;
    }
    nettime_seed = (unsigned long)(IPTR)FindTask(NULL);
#else
    nettime_seed = (unsigned long)time(0) ^ (unsigned long)getpid();
#endif
    nettime_seed ^= (unsigned long)&tz;

    r = nettime_poll(&o, &secs, &micros, &read_at);
#if defined(__AROS__)
    if (SocketBase != NULL) {
        CloseLibrary(SocketBase);
        SocketBase = NULL;
    }
#endif
    if (r != NETTIME_GOT) {
        nettime_say(r == NETTIME_STOP
                        ? "NetTime: stopped, the clock is as it was\n"
                        : "NetTime: no server answered, the clock is as "
                          "it was\n");
        rc = 5;
    } else {
        /* the moments since the answer came in count too */
        nettime_add_micros(&secs, &micros, nettime_now_us() - read_at);
        east = tg_tz_offset_east(&tz, secs);
        local = secs + (unsigned long)east; /* east may be negative */
#if defined(__AROS__)
        nettime_tr->tr_node.io_Command = TR_SETSYSTIME;
        nettime_tr->tr_time.tv_secs = local - UNIX_TO_AMIGA;
        nettime_tr->tr_time.tv_micro = micros;
        if (local < UNIX_TO_AMIGA ||
            DoIO((struct IORequest *)nettime_tr) != 0) {
            nettime_say("NetTime: the clock could not be set\n");
            rc = 5;
        } else {
            if (!o.quiet) {
                nettime_report("NetTime: clock set to ", local, east, "\n");
            }
            if (o.save) {
                BattClockBase = OpenResource((CONST_STRPTR) "battclock.resource");
                if (BattClockBase == NULL) {
                    nettime_say("NetTime: there is no battery clock to "
                                "save to\n");
                } else {
                    /* as SetClock SAVE: local time, or UTC when the Locale
                       preferences say the hardware clock keeps UTC */
                    WriteBattClock((gmt_clock ? secs : local) -
                                   UNIX_TO_AMIGA);
                    if (!o.quiet) {
                        nettime_say("NetTime: battery clock saved\n");
                    }
                }
            }
        }
#else
        (void)gmt_clock;
        if (!o.quiet) {
            nettime_report("NetTime: would set ", local, east,
                           o.save ? " and save it, nothing set on this "
                                    "system\n"
                                  : ", nothing set on this system\n");
        }
#endif
    }
#if defined(__AROS__)
    nettime_timer_close();
#endif
    return rc;
}

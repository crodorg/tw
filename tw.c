/* tw — watch and drive transmission-daemon through transmission-remote.
 * See LICENSE file for copyright and license details.
 *
 * Every daemon call is fork + execvp of transmission-remote with its output
 * captured. Nothing goes through a shell, so a pasted magnet reaches argv as is.
 * The screen is raw termios + VT escapes; no curses.
 */
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#include "config.h"

#define LEN(a)  (sizeof(a) / sizeof((a)[0]))
#undef CTRL
#define CTRL(c) ((c) & 0x1f)
#define ESC     27

typedef struct { char *s; size_t n, cap; } Buf;

/* a row of `transmission-remote -l`; fields point into the output buffer */
enum { L_ID, L_DONE, L_HAVE, L_ETA, L_UP, L_DOWN, L_RATIO, L_STATUS, L_NF };
typedef struct { char *f[L_NF]; char *name; int err, mark, peers; } Tor;

/* a row of `transmission-remote -t ID -f` */
enum { F_IDX, F_DONE, F_PRIO, F_GET, F_SIZE, F_NF };
typedef struct { char *f[F_NF]; char *name; } File;

static const char *trcmd;
static Buf lbuf, fbuf;                 /* raw output the rows point into */
static Tor *tors;
static int ntor, down;                 /* down: no list header = no daemon */
static char *sum[3] = { "", "", "" };  /* Sum: have, up, down */
static int npeer;                      /* peers connected, all torrents */
static File *files;
static int nfile;

static enum { LIST, FILES } view;
static enum { PNONE, PADD, PREMOVE } prompt;
static char pbuf[4096];
static size_t plen;
static int sel, top, fsel, ftop;
static char selid[32], fid[32], fname[256];
static char tids[8192], twhat[300];   /* targets of the pending action */
static char msg[512];
static int help;                       /* the key list covers the screen */
static pid_t jobpid;                   /* torrent start|stop, in the background */
static int jobfd = -1;                 /* its output */
static Buf jobout;
static const char *joing, *jobdone;    /* "stopping", "daemon stopped" */
static long jobt0, nextload;           /* ms: job start, next list reload */

static struct termios orig;
static int rawon, rows = 24, cols = 80;
static volatile sig_atomic_t gotwinch, gotquit;
static Buf fr;                         /* the frame being drawn */

static void
die(const char *s)
{
	if (rawon) {
		tcsetattr(0, TCSAFLUSH, &orig);
		fputs("\033[?25h\033[?1049l", stdout);
	}
	fprintf(stderr, "tw: %s: %s\n", s, strerror(errno));
	exit(1);
}

static void
grow(Buf *b, size_t need)
{
	if (need <= b->cap)
		return;
	b->cap = need > 2 * b->cap ? need : 2 * b->cap;
	if (!(b->s = realloc(b->s, b->cap)))
		die("realloc");
}

static void
add(Buf *b, const char *s, size_t n)
{
	grow(b, b->n + n + 1);
	memcpy(b->s + b->n, s, n);
	b->n += n;
	b->s[b->n] = '\0';
}

static void
adds(Buf *b, const char *s)
{
	add(b, s, strlen(s));
}

static void
copy(char *dst, size_t n, const char *src)
{
	snprintf(dst, n, "%s", src);
}

/* run argv, stdin from /dev/null, stdout + stderr into out; exit status or -1 */
static int
run(const char *const argv[], Buf *out)
{
	int fd[2], st, nul;
	pid_t pid;
	ssize_t r;

	out->n = 0;
	grow(out, 4096);
	out->s[0] = '\0';
	if (pipe(fd) < 0)
		return -1;
	if ((pid = fork()) < 0) {
		close(fd[0]);
		close(fd[1]);
		return -1;
	}
	if (pid == 0) {
		if ((nul = open("/dev/null", O_RDONLY)) >= 0)
			dup2(nul, 0);
		dup2(fd[1], 1);
		dup2(fd[1], 2);
		close(fd[0]);
		close(fd[1]);
		execvp(argv[0], (char *const *)argv);
		fprintf(stderr, "%s: %s\n", argv[0], strerror(errno));
		_exit(127);
	}
	close(fd[1]);
	for (;;) {
		grow(out, out->n + 4096 + 1);
		r = read(fd[0], out->s + out->n, out->cap - out->n - 1);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			break;
		out->n += r;
	}
	out->s[out->n] = '\0';
	close(fd[0]);
	while (waitpid(pid, &st, 0) < 0)
		if (errno != EINTR)
			return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* transmission-remote ARGS... NULL */
static int
tr(Buf *out, ...)
{
	const char *argv[16];
	size_t n = 0;
	va_list ap;

	argv[n++] = trcmd;
	va_start(ap, out);
	while (n < LEN(argv) - 1 && (argv[n] = va_arg(ap, const char *)))
		n++;
	va_end(ap);
	argv[n] = NULL;
	return run(argv, out);
}

/* ── parsing ─────────────────────────────────────────────────────────── */

static char *
nextline(char **p)
{
	char *s = *p, *e;

	if (!s || !*s)
		return NULL;
	if ((e = strchr(s, '\n'))) {
		*e = '\0';
		*p = e + 1;
	} else {
		*p = s + strlen(s);
	}
	if ((e = strchr(s, '\r')))
		*e = '\0';
	return s;
}

static char *
rtrim(char *s)
{
	char *e = s + strlen(s);

	while (e > s && e[-1] == ' ')
		*--e = '\0';
	return s;
}

/* split s on runs of 2+ spaces (values hold single spaces: "20 min",
 * "Up & Down"); returns the field count, or max + 1 when there are more */
static int
split2(char *s, char **f, int max)
{
	char *e;
	int n = 0;

	for (;;) {
		while (*s == ' ')
			s++;
		if (!*s)
			return n;
		if (n == max)
			return max + 1;
		f[n++] = s;
		if (!(e = strstr(s, "  "))) {
			rtrim(s);
			return n;
		}
		*e = '\0';
		s = e + 1;
	}
}

/* next space-delimited token */
static char *
tok(char **p)
{
	char *s = *p, *e;

	while (*s == ' ')
		s++;
	if (!*s)
		return NULL;
	if ((e = strchr(s, ' '))) {
		*e = '\0';
		*p = e + 1;
	} else {
		*p = s + strlen(s);
	}
	return s;
}

/* `-l` output, in place. Right-aligned values do not start at their header
 * offset ("0.00%" starts left of "Done"), so only Name is cut by offset; the
 * rest splits on runs of 2+ spaces. -1: no header (daemon not reachable). */
static int
parse_list(char *s, Tor **out, int *outn, char **sm)
{
	char *line, *p;
	size_t noff;
	Tor *t = NULL, *r;
	int n = 0;

	*out = NULL;
	*outn = 0;
	if (!(line = nextline(&s)) || !strstr(line, "ID") || !(p = strstr(line, "Name")))
		return -1;
	noff = p - line;
	while ((line = nextline(&s))) {
		if (!strncmp(line, "Sum:", 4)) {
			split2(line + 4, sm, 3);
			continue;
		}
		if (strlen(line) <= noff || line[noff - 1] != ' ')
			continue;
		if (!(t = realloc(t, (n + 1) * sizeof(*t))))
			die("realloc");
		r = &t[n];
		r->name = line + noff;
		line[noff - 1] = '\0';
		if (split2(line, r->f, L_NF) != L_NF)
			continue;
		p = r->f[L_ID] + strlen(r->f[L_ID]) - 1;
		if ((r->err = *p == '*'))
			*p = '\0';
		r->mark = 0;
		r->peers = -1;
		n++;
	}
	*out = t;
	*outn = n;
	return 0;
}

/* `-t ID -f` output, in place. Name sits at its header offset, moved by the
 * width of the "N:" index column. -1: no file list (torrent gone). */
static int
parse_files(char *s, File **out, int *outn)
{
	char *line, *p, *c;
	long hoff, noff, off;
	File *f = NULL, *r;
	int n = 0;

	*out = NULL;
	*outn = 0;
	if (!nextline(&s) || !(line = nextline(&s)) ||
	    !(p = strchr(line, '#')) || !(c = strstr(line, "Name")))
		return -1;
	hoff = p - line;
	noff = c - line;
	while ((line = nextline(&s))) {
		if (!(c = strchr(line, ':')))
			continue;
		off = noff + (c - line) - (hoff + 1);
		if (off < 1 || (long)strlen(line) <= off)
			continue;
		if (!(f = realloc(f, (n + 1) * sizeof(*f))))
			die("realloc");
		r = &f[n];
		r->name = line + off;
		line[off - 1] = '\0';
		*c = '\0';
		r->f[F_IDX] = line + strspn(line, " ");
		p = c + 1;
		if (!(r->f[F_DONE] = tok(&p)) || !(r->f[F_PRIO] = tok(&p)) ||
		    !(r->f[F_GET] = tok(&p)))
			continue;
		r->f[F_SIZE] = rtrim(p + strspn(p, " "));
		n++;
	}
	*out = f;
	*outn = n;
	return 0;
}

/* `-t all -i` output: "Id: N" opens a torrent, "Peers: connected to N"
 * sets its count. Returns the total. */
static int
parse_peers(char *s, Tor *t, int n)
{
	char *line, *p, id[32] = "";
	int i, k, total = 0;

	while ((line = nextline(&s))) {
		p = line + strspn(line, " ");
		if (!strncmp(p, "Id: ", 4)) {
			copy(id, sizeof(id), p + 4);
		} else if (!strncmp(p, "Peers: connected to ", 20)) {
			k = atoi(p + 20);
			for (i = 0; i < n; i++)
				if (!strcmp(t[i].f[L_ID], id))
					t[i].peers = k;
			total += k;
		}
	}
	return total;
}

/* a `-l` rate (kB/s, transmission kB = 1000 B) → "630 B/s", "8.4 kB/s",
 * "631 kB/s", "1.2 MB/s"; zero → "" when blank, else "0 B/s" */
static void
fmtrate(const char *kb, char *out, size_t n, int blank)
{
	double b = strtod(kb, NULL) * 1000;

	if (b < 0.5)
		snprintf(out, n, "%s", blank ? "" : "0 B/s");
	else if (b < 1000)
		snprintf(out, n, "%.0f B/s", b);
	else if (b < 9950)       /* rounds to 9.9 at most */
		snprintf(out, n, "%.1f kB/s", b / 1e3);
	else if (b < 999.5e3)
		snprintf(out, n, "%.0f kB/s", b / 1e3);
	else
		snprintf(out, n, "%.1f MB/s", b / 1e6);
}

/* ── state ───────────────────────────────────────────────────────────── */

static void
reload_files(void)
{
	Buf nb = { 0 };
	File *nf;
	int nn;

	tr(&nb, "-t", fid, "-f", NULL);
	if (parse_files(nb.s, &nf, &nn) < 0) {
		free(nb.s);
		view = LIST;
		snprintf(msg, sizeof(msg), "%s: no file list (removed?)", fname);
		return;
	}
	free(fbuf.s);
	free(files);
	fbuf = nb;
	files = nf;
	nfile = nn;
	if (fsel >= nfile)
		fsel = nfile ? nfile - 1 : 0;
}

static void
reload(void)
{
	Buf nb = { 0 }, pb = { 0 };
	Tor *nt;
	char *ns[3] = { "", "", "" };
	char (*mk)[32] = NULL;
	int nn, i, j, nmk = 0;

	if (jobpid)
		return;
	for (i = 0; i < ntor; i++)    /* marks survive a reload by torrent ID */
		nmk += tors[i].mark;
	if (nmk && !(mk = malloc(nmk * sizeof(*mk))))
		die("malloc");
	for (i = 0, nmk = 0; i < ntor; i++)
		if (tors[i].mark)
			copy(mk[nmk++], sizeof(*mk), tors[i].f[L_ID]);
	if (sel >= ntor)          /* keys move sel; keep its torrent selected */
		sel = ntor - 1;
	if (sel < 0)
		sel = 0;
	if (ntor)
		copy(selid, sizeof(selid), tors[sel].f[L_ID]);
	tr(&nb, "-l", NULL);
	free(tors);
	tors = NULL;
	ntor = 0;
	if ((down = parse_list(nb.s, &nt, &nn, ns) < 0)) {
		free(nb.s);
		nb.s = NULL;
	} else {
		tors = nt;
		ntor = nn;
	}
	npeer = 0;
	if (ntor) {
		tr(&pb, "-t", "all", "-i", NULL);
		npeer = parse_peers(pb.s, tors, ntor);
		free(pb.s);
	}
	free(lbuf.s);
	lbuf = nb;
	memcpy(sum, ns, sizeof(sum));
	for (i = 0; i < ntor; i++) {
		if (!strcmp(tors[i].f[L_ID], selid))
			sel = i;
		for (j = 0; j < nmk; j++)
			if (!strcmp(tors[i].f[L_ID], mk[j]))
				tors[i].mark = 1;
	}
	free(mk);
	if (sel >= ntor)
		sel = ntor ? ntor - 1 : 0;
	copy(selid, sizeof(selid), ntor ? tors[sel].f[L_ID] : "");
	if (view == FILES)
		reload_files();
}

/* last non-empty line of b into msg */
static void
lastline(Buf *b)
{
	char *s = b->s, *line, *last = "";

	while ((line = nextline(&s)))
		if (*rtrim(line))
			last = line;
	copy(msg, sizeof(msg), last);
}

/* a daemon job runs: daemon calls wait (the RPC may stall mid-shutdown) */
static int
busy(void)
{
	if (jobpid)
		snprintf(msg, sizeof(msg), "busy: %s the daemon", joing);
	return jobpid != 0;
}

/* run a daemon action: ok → msg = what, else msg = its last output line */
static void
act(const char *what, const char *a1, const char *a2, const char *a3, const char *a4)
{
	Buf b = { 0 };

	if (busy())
		return;
	if (tr(&b, a1, a2, a3, a4, NULL) == 0)
		copy(msg, sizeof(msg), what);
	else
		lastline(&b);
	free(b.s);
	reload();
}

/* the marked torrents, else the cursor row → tids ("1,4,7") and twhat (the
 * name, or "N torrents"). Returns the count; *running: one is not Stopped. */
static int
targets(int *running)
{
	size_t len = 0, k;
	const char *one = "";
	int i, n = 0, any = 0;

	*running = 0;
	tids[0] = '\0';
	for (i = 0; i < ntor; i++)
		any |= tors[i].mark;
	for (i = 0; i < ntor; i++) {
		if (any ? !tors[i].mark : i != sel)
			continue;
		k = strlen(tors[i].f[L_ID]);
		if (len + k + 2 > sizeof(tids)) {
			copy(msg, sizeof(msg), "too many marked torrents");
			return 0;
		}
		if (n)
			tids[len++] = ',';
		memcpy(tids + len, tors[i].f[L_ID], k + 1);
		len += k;
		*running |= strcmp(tors[i].f[L_STATUS], "Stopped") != 0;
		one = tors[i].name;
		n++;
	}
	if (n == 1)
		copy(twhat, sizeof(twhat), one);
	else
		snprintf(twhat, sizeof(twhat), "%d torrents", n);
	return n;
}

static void
clearmarks(void)
{
	int i;

	for (i = 0; i < ntor; i++)
		tors[i].mark = 0;
}

/* p: any target running → pause them all, else start them all */
static void
pausesel(void)
{
	char w[400];
	int running;

	if (!targets(&running))
		return;
	clearmarks();
	snprintf(w, sizeof(w), "%s %s", running ? "paused" : "started", twhat);
	act(w, "-t", tids, running ? "-S" : "-s", NULL);
}

/* remove the targets that targets() last set */
static void
removesel(int del)
{
	char w[400];

	clearmarks();
	snprintf(w, sizeof(w), "removed %s%s", twhat, del ? " and the data" : "");
	act(w, "-t", tids, del ? "--remove-and-delete" : "-r", NULL);
}

static void
addtor(const char *arg)
{
	act("added", "-a", arg, NULL, NULL);
}

static void
toggleget(const File *f)
{
	char w[300];
	int get = !strcmp(f->f[F_GET], "Yes");

	snprintf(w, sizeof(w), "%s %s", get ? "skip" : "fetch", f->name);
	act(w, "-t", fid, get ? "-G" : "-g", f->f[F_IDX]);
}

static void
setprio(const File *f, int dir)
{
	static const char *name[] = { "Low", "Normal", "High" };
	static const char *flag[] = { "-pl", "-pn", "-ph" };
	char w[300];
	int i, cur = 1;

	for (i = 0; i < 3; i++)
		if (!strcmp(f->f[F_PRIO], name[i]))
			cur = i;
	i = cur + dir;
	if (i < 0 || i > 2) {
		snprintf(msg, sizeof(msg), "priority already %s", name[cur]);
		return;
	}
	snprintf(w, sizeof(w), "%s priority %s", f->name, name[i]);
	act(w, "-t", fid, flag[i], f->f[F_IDX]);
}

#ifndef TWTEST
/* ── terminal ────────────────────────────────────────────────────────── */

static void
onsig(int sig)
{
	if (sig == SIGWINCH)
		gotwinch = 1;
	else
		gotquit = 1;
}

static void
getsize(void)
{
	struct winsize ws;

	if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 2 && ws.ws_col > 10) {
		rows = ws.ws_row;
		cols = ws.ws_col;
	}
}

static void
writeall(const char *s, size_t n)
{
	ssize_t r;

	while (n > 0) {
		if ((r = write(1, s, n)) < 0) {
			if (errno == EINTR)
				continue;
			return;
		}
		s += r;
		n -= r;
	}
}

static void
rawmode(void)
{
	struct termios t = orig;

	t.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
	t.c_oflag &= ~OPOST;
	t.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
	t.c_cc[VMIN] = 1;
	t.c_cc[VTIME] = 0;
	if (tcsetattr(0, TCSAFLUSH, &t) < 0)
		die("tcsetattr");
	rawon = 1;
	writeall("\033[?1049h\033[?25l", 14);
	getsize();
}

static void
cooked(void)
{
	static const char s[] = "\033[0m\033[?25h\033[?1049l";

	if (!rawon)
		return;
	writeall(s, sizeof(s) - 1);
	tcsetattr(0, TCSAFLUSH, &orig);
	rawon = 0;
}

static long
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* display width of s; its byte count when it does not decode */
static int
dwidth(const char *s)
{
	wchar_t w[64];
	size_t n = mbstowcs(w, s, LEN(w));
	int k;

	if (n == (size_t)-1 || (k = wcswidth(w, n)) < 0)
		return strlen(s);
	return k;
}

/* notifycmd BODY, not waited for: a stuck notifier must not stall tw */
static void
notify(const char *body)
{
	const char *argv[16];
	size_t n;
	pid_t pid;
	int nul;

	for (n = 0; n < LEN(argv) - 2 && notifycmd[n]; n++)
		argv[n] = notifycmd[n];
	argv[n++] = body;
	argv[n] = NULL;
	if ((pid = fork()) < 0)
		return;
	if (pid == 0) {
		if (fork() == 0) {   /* the grandchild runs it; init reaps it */
			setsid();
			if ((nul = open("/dev/null", O_RDWR)) >= 0) {
				dup2(nul, 0);
				dup2(nul, 1);
				dup2(nul, 2);
			}
			execvp(argv[0], (char *const *)argv);
		}
		_exit(0);
	}
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
		;
}

/* start argv in the background (torrent stop waits up to 20 s for the
 * daemon to exit); the main loop polls its output and keys stay live */
static void
startjob(const char *const argv[], const char *ing, const char *done)
{
	int fd[2], nul;

	if (busy())
		return;
	if (pipe(fd) < 0) {
		snprintf(msg, sizeof(msg), "pipe: %s", strerror(errno));
		return;
	}
	if ((jobpid = fork()) < 0) {
		snprintf(msg, sizeof(msg), "fork: %s", strerror(errno));
		jobpid = 0;
		close(fd[0]);
		close(fd[1]);
		return;
	}
	if (jobpid == 0) {
		setsid();            /* the job outlives tw and its tmux window */
		if ((nul = open("/dev/null", O_RDONLY)) >= 0)
			dup2(nul, 0);
		dup2(fd[1], 1);
		dup2(fd[1], 2);
		close(fd[0]);
		close(fd[1]);
		execvp(argv[0], (char *const *)argv);
		fprintf(stderr, "%s: %s\n", argv[0], strerror(errno));
		_exit(127);
	}
	close(fd[1]);
	fcntl(fd[0], F_SETFL, O_NONBLOCK);
	jobfd = fd[0];
	jobout.n = 0;
	grow(&jobout, 4096);
	jobout.s[0] = '\0';
	joing = ing;
	jobdone = done;
	jobt0 = now();
}

/* job output is ready; at EOF reap the job, tell how it went, reload */
static void
jobread(void)
{
	ssize_t r;
	int st = -1, ok;

	for (;;) {
		grow(&jobout, jobout.n + 4096 + 1);
		r = read(jobfd, jobout.s + jobout.n, jobout.cap - jobout.n - 1);
		if (r > 0) {
			jobout.n += r;
			jobout.s[jobout.n] = '\0';
		} else if (r == 0) {
			break;
		} else if (errno != EINTR) {
			return;          /* EAGAIN: the job still runs */
		}
	}
	close(jobfd);
	jobfd = -1;
	while (waitpid(jobpid, &st, 0) < 0 && errno == EINTR)
		;
	ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
	jobpid = 0;
	if (ok)
		copy(msg, sizeof(msg), jobdone);
	else
		lastline(&jobout);
	if (!ok && !*msg)
		snprintf(msg, sizeof(msg), "%s the daemon failed", joing);
	notify(msg);
	reload();
	nextload = now() + refresh;
}

/* put s in exactly w columns: cut by display width (UTF-8, wide chars
 * count 2), control and invalid bytes shown as '?' — names come from
 * untrusted torrents and must not reach the terminal raw */
static void
cell(const char *s, int w, int right)
{
	mbstate_t st;
	wchar_t wc;
	size_t k, len = strlen(s);
	const char *p;
	int pass, used, cw;

	for (pass = right ? 0 : 1; pass < 2; pass++) {
		memset(&st, 0, sizeof(st));
		used = 0;
		for (p = s; *p; p += k) {
			k = mbrtowc(&wc, p, len - (p - s), &st);
			if (k == (size_t)-1 || k == (size_t)-2 || k == 0) {
				memset(&st, 0, sizeof(st));
				k = 1;
				cw = -1;
			} else {
				cw = wcwidth(wc);
			}
			if (used + (cw < 0 ? 1 : cw) > w)
				break;
			if (pass == 1) {
				if (cw < 0)
					add(&fr, "?", 1);
				else
					add(&fr, p, k);
			}
			used += cw < 0 ? 1 : cw;
		}
		if (pass == 0)
			for (; used < w; used++)
				add(&fr, " ", 1);
	}
	if (!right)
		for (; used < w; used++)
			add(&fr, " ", 1);
}

static void
moveto(int y)
{
	char s[32];

	snprintf(s, sizeof(s), "\033[%d;1H\033[0m\033[2K", y);
	adds(&fr, s);
}

static int
visible(void)
{
	return rows - 2;
}

static void
scroll(int *s, int *t, int n)
{
	if (*s >= n)
		*s = n - 1;
	if (*s < 0)
		*s = 0;
	if (*s < *t)
		*t = *s;
	if (*s >= *t + visible())
		*t = *s - visible() + 1;
	if (*t < 0)
		*t = 0;
}

static void
drawlist(void)
{
	static const char *hdr[] = { "ID", "Done", "Have", "ETA", "Up", "Down", "Ratio", "Status" };
	static const int w[] = { 5, 6, 9, 8, 9, 9, 6, 11 };
	static const int right[] = { 1, 1, 1, 0, 1, 1, 1, 0 };
	int i, j, y, narrow, nw = cols;
	const Tor *t;
	char id[40];

	nw -= 2 + 6;        /* the mark column, Peers */
	for (i = 0; i < L_NF; i++)
		nw -= w[i] + 1;
	narrow = nw < 20;   /* drop Have and Ratio first */
	if (narrow)
		nw += w[L_HAVE] + w[L_RATIO] + 2;
	if (nw < 1)
		nw = 1;
	moveto(1);
	adds(&fr, "\033[1m  ");
	for (i = 0; i < L_NF; i++) {
		if (narrow && (i == L_HAVE || i == L_RATIO))
			continue;
		cell(hdr[i], w[i], right[i]);
		adds(&fr, " ");
	}
	cell("Peers", 5, 1);
	adds(&fr, " ");
	cell("Name", nw, 0);
	scroll(&sel, &top, ntor);
	for (y = 0, j = top; y < visible(); y++, j++) {
		moveto(y + 2);
		if (j >= ntor)
			continue;
		t = &tors[j];
		if (j == sel)
			adds(&fr, "\033[7m");
		if (t->err)
			adds(&fr, "\033[31m");
		else if (t->mark)
			adds(&fr, "\033[33m");
		adds(&fr, t->mark ? "• " : "  ");
		for (i = 0; i < L_NF; i++) {
			if (narrow && (i == L_HAVE || i == L_RATIO))
				continue;
			if (i == L_ID && t->err) {
				snprintf(id, sizeof(id), "%s*", t->f[i]);
				cell(id, w[i], 1);
			} else if (i == L_UP || i == L_DOWN) {
				fmtrate(t->f[i], id, sizeof(id), 1);
				cell(id, w[i], 1);
			} else {
				cell(t->f[i], w[i], right[i]);
			}
			adds(&fr, " ");
		}
		if (t->peers < 0)
			*id = '\0';
		else
			snprintf(id, sizeof(id), "%d", t->peers);
		cell(id, 5, 1);
		adds(&fr, " ");
		cell(t->name, nw, 0);
	}
	if (down) {
		moveto(2);
		cell("daemon not running — S: torrent start", cols - 1, 0);
	}
}

static void
drawfiles(void)
{
	static const char *hdr[] = { "#", "Done", "Prio", "Get", "Size" };
	static const int w[] = { 4, 6, 6, 3, 9 };
	static const int right[] = { 1, 1, 0, 0, 1 };
	int i, j, y, nw = cols;
	const File *f;

	for (i = 0; i < F_NF; i++)
		nw -= w[i] + 1;
	if (nw < 1)
		nw = 1;
	moveto(1);
	adds(&fr, "\033[1m");
	for (i = 0; i < F_NF; i++) {
		cell(hdr[i], w[i], right[i]);
		adds(&fr, " ");
	}
	cell("Name", nw, 0);
	scroll(&fsel, &ftop, nfile);
	for (y = 0, j = ftop; y < visible(); y++, j++) {
		moveto(y + 2);
		if (j >= nfile)
			continue;
		f = &files[j];
		if (j == fsel)
			adds(&fr, "\033[7m");
		else if (strcmp(f->f[F_GET], "Yes"))
			adds(&fr, "\033[2m");
		for (i = 0; i < F_NF; i++) {
			cell(f->f[i], w[i], right[i]);
			adds(&fr, " ");
		}
		cell(f->name, nw, 0);
	}
}

static const char *helptext[] = {
	"torrent list — p, d and D act on the marked torrents, else on the cursor row",
	"  j k  ↑ ↓     down, up",
	"  g G          top, bottom",
	"  ^D ^U        half a page down, up",
	"  Space        mark or unmark, then down",
	"  v            mark all; none when all are marked",
	"  Esc          clear the marks",
	"  l Enter      the file list",
	"  p            pause; start when all are stopped",
	"  d            remove, keep the data",
	"  D            remove and delete the data (asks y/n)",
	"  a            add a magnet, URL or .torrent (the clipboard fills the prompt)",
	"  S            start the daemon (torrent start, in the background)",
	"  X            stop the daemon (torrent stop, in the background)",
	"  r            reload now",
	"  ?            this help",
	"  q            quit",
	"",
	"file list",
	"  Space        skip or fetch the file",
	"  + -          raise or lower the priority",
	"  h Esc q      back to the torrent list",
};

static void
drawhelp(void)
{
	int y;

	for (y = 0; y < rows - 1; y++) {
		moveto(y + 1);
		if (y >= (int)LEN(helptext))
			continue;
		if (*helptext[y] && *helptext[y] != ' ')
			adds(&fr, "\033[1m");
		cell(helptext[y], cols - 1, 0);
	}
}

static void
draw(void)
{
	char s[600], up[32], dn[32], tag[64];
	const char *p;
	int y = rows, room, i, tagw, nmark = 0;

	fr.n = 0;
	adds(&fr, "\033[?2026h");
	for (i = 0; i < ntor; i++)
		nmark += tors[i].mark;
	if (help)
		drawhelp();
	else if (view == LIST)
		drawlist();
	else
		drawfiles();
	moveto(y);
	if (prompt == PADD) {
		adds(&fr, "add: ");
		room = cols - 6;
		p = pbuf;
		while ((int)strlen(p) > room)   /* show the tail of a long magnet */
			p++;
		cell(p, cols - 6, 0);
		snprintf(s, sizeof(s), "\033[%d;%dH\033[?25h", y,
		    6 + (int)(strlen(p) < (size_t)room ? strlen(p) : (size_t)room));
		adds(&fr, s);
	} else {
		if (jobpid) {
			snprintf(tag, sizeof(tag), "\033[33m◌ %s %lds", joing, (now() - jobt0) / 1000);
		} else if (down) {
			copy(tag, sizeof(tag), "\033[31m○ no daemon");
		} else {
			copy(tag, sizeof(tag), "\033[32m● connected");
		}
		tagw = dwidth(tag + 5) + 2;   /* the color is 5 bytes */
		adds(&fr, tag);
		adds(&fr, "\033[0m  ");
		if (help)
			copy(s, sizeof(s), "any key closes the help");
		else if (prompt == PREMOVE)
			snprintf(s, sizeof(s), "remove %s and DELETE the data? y/n", twhat);
		else if (*msg)
			copy(s, sizeof(s), msg);
		else if (down)
			copy(s, sizeof(s), "S start the daemon  ? help");
		else if (view == FILES)
			snprintf(s, sizeof(s), "%s — Space skip/fetch  +/- priority  h back", fname);
		else {
			fmtrate(sum[1], up, sizeof(up), 0);
			fmtrate(sum[2], dn, sizeof(dn), 0);
			if (nmark)
				snprintf(s, sizeof(s), "%d torrents  %d marked  %s  ↓ %s  ↑ %s  %d peers  ? help",
				    ntor, nmark, sum[0], dn, up, npeer);
			else
				snprintf(s, sizeof(s), "%d torrents  %s  ↓ %s  ↑ %s  %d peers  ? help",
				    ntor, sum[0], dn, up, npeer);
		}
		if (cols - 1 - tagw > 0)
			cell(s, cols - 1 - tagw, 0);
		adds(&fr, "\033[?25l");
	}
	adds(&fr, "\033[?2026l");
	writeall(fr.s, fr.n);
}

static void
startadd(void)
{
	Buf b = { 0 };
	char *s;
	size_t n;

	plen = 0;
	pbuf[0] = '\0';
	if (run(clipcmd, &b) == 0) {
		s = b.s + strspn(b.s, " \t\n");
		s[strcspn(s, "\r\n")] = '\0';
		n = strlen(s);
		if (n < sizeof(pbuf) && (!strncmp(s, "magnet:", 7) || !strncmp(s, "http", 4) ||
		    (n > 8 && !strcmp(s + n - 8, ".torrent")))) {
			memcpy(pbuf, s, n + 1);
			plen = n;
		}
	}
	free(b.s);
	prompt = PADD;
}

static void
move(int *s, int d)
{
	*s += d;
}

/* one key; returns 0 to quit */
static int
key(int c)
{
	int half = visible() / 2 > 0 ? visible() / 2 : 1;
	int *s = view == LIST ? &sel : &fsel;
	int n = view == LIST ? ntor : nfile;
	int i, all, running;

	if (help) {          /* any key only closes the help */
		help = 0;
		return 1;
	}
	if (prompt == PADD) {
		if (c == '\r' || c == '\n') {
			prompt = PNONE;
			if (plen)
				addtor(pbuf);
		} else if (c == ESC) {
			prompt = PNONE;
		} else if (c == 127 || c == CTRL('h')) {
			while (plen > 0 && (pbuf[--plen] & 0xc0) == 0x80)
				;
			pbuf[plen] = '\0';
		} else if (c == CTRL('u')) {
			plen = 0;
			pbuf[0] = '\0';
		} else if ((unsigned char)c >= 0x20 && plen < sizeof(pbuf) - 1) {
			pbuf[plen++] = c;
			pbuf[plen] = '\0';
		}
		return 1;
	}
	if (prompt == PREMOVE) {
		prompt = PNONE;
		if (c == 'y')
			removesel(1);
		return 1;
	}
	*msg = '\0';
	switch (c) {
	case 'q':
		if (view == FILES) {
			view = LIST;
			return 1;
		}
		return 0;
	case CTRL('c'):
		return 0;
	case CTRL('z'):
		cooked();
		raise(SIGTSTP);
		rawmode();
		break;
	case 'j': move(s, 1); break;
	case 'k': move(s, -1); break;
	case 'g': *s = 0; break;
	case 'G': *s = n - 1; break;
	case CTRL('d'): move(s, half); break;
	case CTRL('u'): move(s, -half); break;
	case 'r': reload(); break;
	case '?': help = 1; break;
	}
	if (view == LIST) {
		switch (c) {
		case '\r': case 'l':
			if (!ntor || busy())
				break;
			copy(fid, sizeof(fid), tors[sel].f[L_ID]);
			copy(fname, sizeof(fname), tors[sel].name);
			view = FILES;
			fsel = ftop = 0;
			reload_files();
			break;
		case ' ':
			if (!ntor)
				break;
			tors[sel].mark = !tors[sel].mark;
			move(s, 1);
			break;
		case 'v':
			for (i = 0, all = 1; i < ntor; i++)
				all &= tors[i].mark;
			for (i = 0; i < ntor; i++)
				tors[i].mark = !all;
			break;
		case ESC: clearmarks(); break;
		case 'p': if (ntor) pausesel(); break;
		case 'd': if (ntor && targets(&running)) removesel(0); break;
		case 'D': if (ntor && targets(&running)) prompt = PREMOVE; break;
		case 'a': startadd(); break;
		case 'S': startjob(startcmd, "starting", "daemon started"); break;
		case 'X': startjob(stopcmd, "stopping", "daemon stopped"); break;
		}
	} else {
		switch (c) {
		case 'h': case ESC: view = LIST; break;
		case ' ': if (nfile) toggleget(&files[fsel]); break;
		case '+': if (nfile) setprio(&files[fsel], 1); break;
		case '-': if (nfile) setprio(&files[fsel], -1); break;
		}
	}
	return 1;
}

int
main(int argc, char *argv[])
{
	struct sigaction sa;
	struct pollfd pfd[2] = { { 0, POLLIN, 0 }, { -1, POLLIN, 0 } };
	unsigned char in[256];
	long wait;
	ssize_t n;
	int i, r, c;

	if (argc == 2 && !strcmp(argv[1], "-v")) {
		puts("tw-" VERSION);
		return 0;
	}
	if (argc > 1) {
		fputs("usage: tw [-v]\n", stderr);
		return 1;
	}
	setlocale(LC_CTYPE, "");
	if (!(trcmd = getenv("TW_TR")) || !*trcmd)
		trcmd = remote;
	if (!isatty(0) || !isatty(1)) {
		fputs("tw: needs a terminal\n", stderr);
		return 1;
	}
	if (tcgetattr(0, &orig) < 0)
		die("tcgetattr");
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = onsig;   /* no SA_RESTART: poll returns EINTR */
	sigaction(SIGWINCH, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	atexit(cooked);
	rawmode();
	reload();
	nextload = now() + refresh;
	for (;;) {
		if (gotquit)
			break;
		if (gotwinch) {
			gotwinch = 0;
			getsize();
		}
		draw();
		/* a job: redraw each second for its clock, no reloads */
		wait = jobpid ? 1000 - (now() - jobt0) % 1000 : nextload - now();
		pfd[1].fd = jobfd;    /* -1: poll skips it */
		r = poll(pfd, 2, wait > 0 ? wait : 0);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			die("poll");
		}
		if (r == 0) {
			if (!jobpid) {
				reload();
				nextload = now() + refresh;
			}
			continue;
		}
		if (pfd[1].revents)
			jobread();
		if (!pfd[0].revents)
			continue;
		if ((n = read(0, in, sizeof(in))) <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			break;
		}
		for (i = 0; i < n; i++) {
			c = in[i];
			if (c == ESC && i + 2 < n && in[i + 1] == '[') {
				/* CSI: arrows map to j/k, the rest is dropped */
				for (i += 2; i < n && (in[i] < 0x40 || in[i] > 0x7e); i++)
					;
				if (i >= n)
					break;
				if (in[i] == 'A')
					c = 'k';
				else if (in[i] == 'B')
					c = 'j';
				else
					continue;
			}
			if (!key(c))
				return 0;
		}
	}
	return 0;
}

#else
/* ── tests: tw-test list FILE | files FILE | peers LIST INFO | rate | act ── */

static char *
slurp(const char *path)
{
	Buf b = { 0 };
	char tmp[4096];
	size_t n;
	FILE *fp;

	if (!(fp = fopen(path, "r")))
		die(path);
	grow(&b, 1);
	b.s[0] = '\0';
	while ((n = fread(tmp, 1, sizeof(tmp), fp)) > 0)
		add(&b, tmp, n);
	fclose(fp);
	return b.s;
}

int
main(int argc, char *argv[])
{
	char *ns[3] = { "", "", "" };
	Tor *t;
	File *f;
	int n, i, j;

	setlocale(LC_CTYPE, "");
	if (!(trcmd = getenv("TW_TR")) || !*trcmd)
		trcmd = remote;
	if (argc == 3 && !strcmp(argv[1], "list")) {
		if (parse_list(slurp(argv[2]), &t, &n, ns) < 0) {
			puts("down");
			return 0;
		}
		for (i = 0; i < n; i++) {
			for (j = 0; j < L_NF; j++)
				printf("%s|", t[i].f[j]);
			printf("%d|%s\n", t[i].err, t[i].name);
		}
		printf("sum|%s|%s|%s\n", ns[0], ns[1], ns[2]);
	} else if (argc == 3 && !strcmp(argv[1], "files")) {
		if (parse_files(slurp(argv[2]), &f, &n) < 0) {
			puts("gone");
			return 0;
		}
		for (i = 0; i < n; i++) {
			for (j = 0; j < F_NF; j++)
				printf("%s|", f[i].f[j]);
			printf("%s\n", f[i].name);
		}
	} else if (argc == 4 && !strcmp(argv[1], "peers")) {
		if (parse_list(slurp(argv[2]), &t, &n, ns) < 0)
			return 1;
		j = parse_peers(slurp(argv[3]), t, n);
		for (i = 0; i < n; i++)
			printf("%s|%d\n", t[i].f[L_ID], t[i].peers);
		printf("total|%d\n", j);
	} else if (argc == 2 && !strcmp(argv[1], "rate")) {
		static const char *in[] = { "0.0", "0.04", "0.1", "0.9", "1.0", "9.9",
		    "9.99", "10.0", "630.8", "999.9", "1000.0", "1234.5", "56789.0" };
		char a[32], b[32];

		for (i = 0; i < (int)LEN(in); i++) {
			fmtrate(in[i], a, sizeof(a), 1);
			fmtrate(in[i], b, sizeof(b), 0);
			printf("%s|%s|%s\n", in[i], a, b);
		}
	} else if (argc == 2 && !strcmp(argv[1], "act")) {
		/* every action once; fake-tr logs the argv it gets */
		reload();
		sel = 1;
		pausesel();                              /* Idle → -t 2 -S */
		reload();
		sel = 0;
		pausesel();                              /* Stopped → -t 1 -s */
		tors[0].mark = tors[3].mark = 1;
		pausesel();                              /* both Stopped → -t 1,4 -s */
		tors[0].mark = tors[1].mark = 1;
		pausesel();                              /* one running → -t 1,2 -S */
		sel = 1;
		targets(&j);
		removesel(0);                            /* -t 2 -r */
		tors[1].mark = tors[2].mark = 1;
		targets(&j);
		removesel(1);                            /* -t 2,3 --remove-and-delete */
		tors[5].mark = 1;
		reload();                                /* the mark survives a reload */
		targets(&j);
		removesel(0);                            /* -t 7 -r */
		puts(msg);
		addtor("magnet:?xt=urn:btih:abc&dn=a b;c$(touch /tmp/tw-pwn)`id`'\"");
		addtor("/tmp/x y.torrent");
		copy(fid, sizeof(fid), "2");
		view = FILES;
		reload_files();
		toggleget(&files[0]);                    /* Yes → -G */
		toggleget(&files[1]);                    /* No → -g */
		setprio(&files[0], -1);                  /* High → -pn */
		setprio(&files[1], 1);                   /* Normal → -ph */
		setprio(&files[2], 1);                   /* Low → -pn */
		setprio(&files[0], 1);                   /* High: no call */
		puts(msg);
	} else {
		fputs("usage: tw-test list FILE | files FILE | peers LIST INFO | rate | act\n", stderr);
		return 1;
	}
	return 0;
}
#endif

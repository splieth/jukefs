/*
 * mkfs.jukefs - turns a folder full of mp3s into a jukefs image
 *
 * superblock, then all files in one piece each, then the metadata. all the
 * dirty work (tags, cleaning names, duplicates, sorting) happens here so
 * the kernel part stays small (and because you have printf here).
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <dirent.h>
#include <time.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>

#include "jukefs_fs.h"
#include "id3.h"

typedef unsigned int u32;

#define NAME_BASE_MAX	(JUKEFS_MAXNAME - 16)	/* room for " (N)" and ".mp3" */

struct track {
	char		*path;
	u32		size;
	u32		mtime;
	u32		trackno;
	u32		start;
	char		*str[JUKEFS_NFIELDS];
	u32		off[JUKEFS_NFIELDS];
};

struct view_def {
	const char	*name;
	int		depth;
	int		key[JUKEFS_MAX_DEPTH + 1];
};

/* keep these sorted by name! the kernel does a binary search */
static const struct view_def views[] = {
	{ "all",    0, { JUKEFS_F_FLAT } },
	{ "artist", 2, { JUKEFS_F_ARTIST, JUKEFS_F_ALBUM, JUKEFS_F_LEAF } },
	{ "genre",  3, { JUKEFS_F_GENRE, JUKEFS_F_ARTIST, JUKEFS_F_ALBUM,
			 JUKEFS_F_LEAF } },
	{ "year",   3, { JUKEFS_F_YEAR, JUKEFS_F_ARTIST, JUKEFS_F_ALBUM,
			 JUKEFS_F_LEAF } },
};
#define NVIEWS	(sizeof(views) / sizeof(views[0]))

static struct track *tracks;
static size_t ntracks, tracks_alloc;
static int verbose = 1;

static void die(const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "mkfs.jukefs: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	exit(1);
}

static void *xmalloc(size_t n)
{
	void *p = malloc(n ? n : 1);

	if (!p)
		die("out of memory");
	return p;
}

static void *xrealloc(void *p, size_t n)
{
	p = realloc(p, n ? n : 1);
	if (!p)
		die("out of memory");
	return p;
}

static char *xstrdup(const char *s)
{
	return strcpy(xmalloc(strlen(s) + 1), s);
}

static char *xprintf(const char *fmt, ...)
{
	va_list ap;
	char *s;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	s = xmalloc(n + 1);
	va_start(ap, fmt);
	vsnprintf(s, n + 1, fmt, ap);
	va_end(ap);
	return s;
}

/* cut, but not in the middle of a utf-8 char */
static void truncate_utf8(char *s, size_t max)
{
	if (strlen(s) <= max)
		return;
	while (max > 0 && ((unsigned char)s[max] & 0xc0) == 0x80)
		max--;
	s[max] = '\0';
}

/* tag -> file name. "/" becomes "-" (AC/DC!), control chars "_", no
 * leading dot, never empty. eats s */
static char *clean(char *s, const char *fallback)
{
	char *p, *start = s;
	size_t len;

	if (!s)
		return xstrdup(fallback);
	while (*start == ' ' || *start == '\t')
		start++;
	memmove(s, start, strlen(start) + 1);
	for (len = strlen(s); len > 0 && (s[len - 1] == ' ' ||
					  s[len - 1] == '\t'); len--)
		s[len - 1] = '\0';
	for (p = s; *p; p++) {
		if (*p == '/')
			*p = '-';
		else if ((unsigned char)*p < 0x20 || *p == 0x7f)
			*p = '_';
	}
	if (s[0] == '.')
		s[0] = '_';
	truncate_utf8(s, NAME_BASE_MAX);
	if (!s[0]) {
		free(s);
		return xstrdup(fallback);
	}
	return s;
}

static char *mp3_name(char *base)
{
	char *s;

	truncate_utf8(base, NAME_BASE_MAX);
	s = xprintf("%s.mp3", base);
	free(base);
	return s;
}

/* ---- scanning ---- */

static int is_mp3(const char *name)
{
	size_t n = strlen(name);

	return n > 4 && !strcasecmp(name + n - 4, ".mp3");
}

static void add_track(const char *path, const struct stat *st)
{
	struct id3_tags tags;
	struct track *t;
	const char *base;
	char *title;

	if (st->st_size > 0xffffffffLL) {
		fprintf(stderr, "mkfs.jukefs: %s: too large, skipped\n", path);
		return;
	}
	if (ntracks + 1 >= JUKEFS_MAX_TRACKS)
		die("too many files");
	if (id3_read(path, &tags) < 0) {
		fprintf(stderr, "mkfs.jukefs: %s: %s, skipped\n",
			path, strerror(errno));
		return;
	}
	if (ntracks == tracks_alloc) {
		tracks_alloc = tracks_alloc ? 2 * tracks_alloc : 1024;
		tracks = xrealloc(tracks, tracks_alloc * sizeof(*tracks));
	}
	t = &tracks[ntracks++];
	memset(t, 0, sizeof(*t));
	t->path = xstrdup(path);
	t->size = st->st_size;
	t->mtime = st->st_mtime;
	t->trackno = tags.trackno;

	/* no title: file name without .mp3 */
	base = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
	title = tags.title ? tags.title :
		id3_utf8((const unsigned char *)base, strlen(base) - 4);

	t->str[JUKEFS_F_ARTIST] = clean(tags.artist, "Unknown Artist");
	t->str[JUKEFS_F_ALBUM] = clean(tags.album, "Unknown Album");
	t->str[JUKEFS_F_TITLE] = clean(title, "Unknown Title");
	t->str[JUKEFS_F_GENRE] = clean(tags.genre, "Unknown Genre");
	t->str[JUKEFS_F_YEAR] = tags.year ? xprintf("%d", tags.year) :
					    xstrdup("Unknown Year");
	if (t->trackno)
		t->str[JUKEFS_F_LEAF] = mp3_name(xprintf("%02u - %s",
				t->trackno, t->str[JUKEFS_F_TITLE]));
	else
		t->str[JUKEFS_F_LEAF] = mp3_name(xstrdup(t->str[JUKEFS_F_TITLE]));
	t->str[JUKEFS_F_FLAT] = mp3_name(xprintf("%s - %s",
			t->str[JUKEFS_F_ARTIST], t->str[JUKEFS_F_TITLE]));

	if (verbose > 1)
		printf("%s\n    %s / %s / %s / %s / %s\n", path,
		       t->str[JUKEFS_F_ARTIST], t->str[JUKEFS_F_ALBUM],
		       t->str[JUKEFS_F_LEAF], t->str[JUKEFS_F_GENRE],
		       t->str[JUKEFS_F_YEAR]);
}

static int skip_hidden(const struct dirent *d)
{
	return d->d_name[0] != '.';
}

static void scan(const char *dir)
{
	struct dirent **list;
	int i, n;

	n = scandir(dir, &list, skip_hidden, alphasort);
	if (n < 0) {
		fprintf(stderr, "mkfs.jukefs: %s: %s\n", dir, strerror(errno));
		return;
	}
	for (i = 0; i < n; i++) {
		char *path = xprintf("%s/%s", dir, list[i]->d_name);
		struct stat st;

		if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
			scan(path);
		else if (is_mp3(path) && stat(path, &st) == 0 &&
			 S_ISREG(st.st_mode))
			add_track(path, &st);
		free(path);
		free(list[i]);
	}
	free(list);
}

/* strtab: every string exactly once. same offset = same string, the
 * kernel relies on that */

struct str {
	struct str	*next;
	u32		off;
	char		s[1];	/* wtf, why does this work? s[1] and then
				 * malloc more. cd got it from some kernel code */
};

#define STR_HASH	65536
static struct str *str_hash[STR_HASH];
static char *strtab;
static size_t strtab_size, strtab_alloc;

static u32 intern(const char *s)
{
	unsigned long h = 2166136261UL;
	const unsigned char *p;
	struct str *e;
	size_t len = strlen(s) + 1;

	for (p = (const unsigned char *)s; *p; p++)
		h = (h ^ *p) * 16777619UL;
	for (e = str_hash[h % STR_HASH]; e; e = e->next)
		if (!strcmp(e->s, s))
			return e->off;

	e = xmalloc(sizeof(*e) + len);
	strcpy(e->s, s);
	e->off = strtab_size;
	e->next = str_hash[h % STR_HASH];
	str_hash[h % STR_HASH] = e;

	if (strtab_size + len > strtab_alloc) {
		strtab_alloc = 2 * strtab_alloc + len + 4096;
		strtab = xrealloc(strtab, strtab_alloc);
	}
	memcpy(strtab + strtab_size, s, len);
	strtab_size += len;
	return e->off;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: mkfs.jukefs [-b blocksize] [-q] [-v] <music dir> "
		"<image|device>\n"
		"  -b  block size: 512, 1024, 2048 or 4096 (default 4096)\n"
		"  -q  quiet\n"
		"  -v  verbose: print the tags of every file\n");
	exit(2);
}

int main(int argc, char **argv)
{
	u32 bs = 4096;
	char *dir;
	size_t n;
	int c;

	while ((c = getopt(argc, argv, "b:qvh")) != -1) {
		switch (c) {
		case 'b':
			bs = strtoul(optarg, NULL, 10);
			if (bs < JUKEFS_MIN_BLOCK || bs > JUKEFS_MAX_BLOCK ||
			    (bs & (bs - 1)))
				die("invalid block size %s", optarg);
			break;
		case 'q':
			verbose = 0;
			break;
		case 'v':
			verbose = 2;
			break;
		default:
			usage();
		}
	}
	if (argc - optind != 2)
		usage();

	dir = xstrdup(argv[optind]);
	for (n = strlen(dir); n > 1 && dir[n - 1] == '/'; n--)
		dir[n - 1] = '\0';
	scan(dir);
	build(argv[optind + 1], bs);
	return 0;
}

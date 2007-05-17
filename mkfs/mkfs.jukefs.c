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

		/* links to files yes, to dirs no (cd had a loop in his collection) */
		if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode))
			scan(path);
		else if (is_mp3(path) && stat(path, &st) == 0 &&
			 S_ISREG(st.st_mode))
			add_track(path, &st);
		free(path);
		free(list[i]);
	}
	free(list);
}

/*
 * same names get " (2)", " (3)" ... and we keep going until nothing
 * clashes. LEAF per album, FLAT globally. brute force, but good enough
 */

static int uniq_field, uniq_per_album;

static int same_name(const struct track *a, const struct track *b)
{
	if (uniq_per_album &&
	    (strcmp(a->str[JUKEFS_F_ARTIST], b->str[JUKEFS_F_ARTIST]) ||
	     strcmp(a->str[JUKEFS_F_ALBUM], b->str[JUKEFS_F_ALBUM])))
		return 0;
	return !strcmp(a->str[uniq_field], b->str[uniq_field]);
}

static int cmp_uniq(const void *pa, const void *pb)
{
	const struct track *a = *(struct track * const *)pa;
	const struct track *b = *(struct track * const *)pb;
	int c;

	if (uniq_per_album) {
		c = strcmp(a->str[JUKEFS_F_ARTIST], b->str[JUKEFS_F_ARTIST]);
		if (c)
			return c;
		c = strcmp(a->str[JUKEFS_F_ALBUM], b->str[JUKEFS_F_ALBUM]);
		if (c)
			return c;
	}
	c = strcmp(a->str[uniq_field], b->str[uniq_field]);
	return c ? c : strcmp(a->path, b->path);
}

static void make_unique(int field, int per_album)
{
	struct track **v = xmalloc(ntracks * sizeof(*v));
	size_t i, first;
	int changed;

	uniq_field = field;
	uniq_per_album = per_album;
	for (i = 0; i < ntracks; i++)
		v[i] = &tracks[i];
	do {
		changed = 0;
		qsort(v, ntracks, sizeof(*v), cmp_uniq);
		for (first = 0, i = 1; i < ntracks; i++) {
			char *name;

			if (!same_name(v[first], v[i])) {
				first = i;
				continue;
			}
			name = v[i]->str[field];
			name[strlen(name) - 4] = '\0';		/* drop ".mp3" */
			v[i]->str[field] = mp3_name(xprintf("%s (%u)", name,
						    (unsigned)(i - first + 1)));
			free(name);
			changed = 1;
		}
	} while (changed);
	free(v);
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

/* views: track ids sorted by the view's keys */

static const struct view_def *cur_view;

static int cmp_view(const void *pa, const void *pb)
{
	const struct track *a = &tracks[*(const u32 *)pa];
	const struct track *b = &tracks[*(const u32 *)pb];
	int l, c;

	for (l = 0; l <= cur_view->depth; l++) {
		c = strcmp(a->str[cur_view->key[l]], b->str[cur_view->key[l]]);
		if (c)
			return c;
	}
	return 0;
}

static void sort_view(const struct view_def *vd, u32 *index)
{
	u32 i;

	for (i = 0; i < ntracks; i++)
		index[i] = i;
	cur_view = vd;
	qsort(index, ntracks, sizeof(*index), cmp_view);
	for (i = 1; i < ntracks; i++)
		if (cmp_view(&index[i - 1], &index[i]) == 0)
			die("internal error: duplicate path in /%s", vd->name);
}

/* ---- writing ---- */

static __le32 le32(u32 v)
{
	unsigned char b[4];
	__le32 r;

	b[0] = v;
	b[1] = v >> 8;
	b[2] = v >> 16;
	b[3] = v >> 24;
	memcpy(&r, b, 4);
	return r;
}

/* must be exactly the kernel's crc32_le(~0, ...) ^ ~0 */
static u32 crc32(const unsigned char *p, size_t len)
{
	u32 crc = ~0U;
	int k;

	while (len--) {
		crc ^= *p++;
		for (k = 0; k < 8; k++)
			/* -(crc & 1) is 0 or 0xffffffff. magic from the
			 * internet, but it matches the kernel */
			crc = (crc >> 1) ^ (0xedb88320U & -(crc & 1));
	}
	return ~crc;
}

static void write_all(int fd, const void *buf, size_t len, const char *what)
{
	const char *p = buf;
	ssize_t n;

	while (len > 0) {
		n = write(fd, p, len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			die("%s: write: %s", what, strerror(errno));
		p += n;
		len -= n;
	}
}

static void write_zeros(int fd, size_t len, const char *what)
{
	static const char zero[JUKEFS_MAX_BLOCK];

	while (len > 0) {
		size_t n = len < sizeof(zero) ? len : sizeof(zero);

		write_all(fd, zero, n, what);
		len -= n;
	}
}

static void copy_file(int out, const struct track *t, u32 bs, const char *img)
{
	static char buf[65536];
	u32 left = t->size;
	ssize_t n;
	int in;

	in = open(t->path, O_RDONLY);
	if (in < 0)
		die("%s: %s", t->path, strerror(errno));
	while (left > 0) {
		n = read(in, buf, left < sizeof(buf) ? left : sizeof(buf));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			die("%s: file shrank while building the image", t->path);
		write_all(out, buf, n, img);
		left -= n;
	}
	close(in);
	write_zeros(out, (bs - t->size % bs) % bs, img);
}

static u32 blocks(unsigned long long bytes, u32 bs)
{
	unsigned long long n = (bytes + bs - 1) / bs;

	if (n > 0xffffffffULL)
		die("image too large for jukefs");
	return n;
}

static void build(const char *img, u32 bs)
{
	struct jukefs_super sb;
	struct jukefs_track *dt;
	struct jukefs_view *dv;
	__le32 *index;
	unsigned char *meta, *super;
	unsigned long long cur, meta_size;
	u32 *ids, i, v, f, meta_block, nblocks;
	struct stat st;
	int fd;

	/* names + strings */
	make_unique(JUKEFS_F_LEAF, 1);
	make_unique(JUKEFS_F_FLAT, 0);
	for (v = 0; v < NVIEWS; v++)
		intern(views[v].name);
	for (i = 0; i < ntracks; i++)
		for (f = 0; f < JUKEFS_NFIELDS; f++)
			tracks[i].off[f] = intern(tracks[i].str[f]);

	/* block 0 superblock, then data, then metadata */
	cur = 1;
	for (i = 0; i < ntracks; i++) {
		tracks[i].start = cur;
		cur += blocks(tracks[i].size, bs);
	}
	meta_size = (unsigned long long)ntracks * sizeof(*dt) +
		    NVIEWS * sizeof(*dv) +
		    (unsigned long long)NVIEWS * ntracks * sizeof(*index) +
		    strtab_size;
	if (meta_size > 0xffffffffULL ||
	    cur + blocks(meta_size, bs) > 0xffffffffULL)
		die("image too large for jukefs");
	meta_block = cur;
	nblocks = cur + blocks(meta_size, bs);

	meta = xmalloc(meta_size);
	memset(meta, 0, meta_size);
	dt = (struct jukefs_track *)meta;
	dv = (struct jukefs_view *)(dt + ntracks);
	index = (__le32 *)(dv + NVIEWS);
	for (i = 0; i < ntracks; i++) {
		dt[i].start = le32(tracks[i].start);
		dt[i].size = le32(tracks[i].size);
		dt[i].mtime = le32(tracks[i].mtime);
		dt[i].trackno = le32(tracks[i].trackno);
		for (f = 0; f < JUKEFS_NFIELDS; f++)
			dt[i].str[f] = le32(tracks[i].off[f]);
	}
	ids = xmalloc(ntracks * sizeof(*ids));
	for (v = 0; v < NVIEWS; v++) {
		dv[v].name = le32(intern(views[v].name));
		dv[v].depth = le32(views[v].depth);
		for (f = 0; f <= (u32)views[v].depth; f++)
			dv[v].key[f] = le32(views[v].key[f]);
		sort_view(&views[v], ids);
		for (i = 0; i < ntracks; i++)
			index[v * ntracks + i] = le32(ids[i]);
	}
	free(ids);
	memcpy(index + NVIEWS * ntracks, strtab, strtab_size);

	memset(&sb, 0, sizeof(sb));
	sb.magic = le32(JUKEFS_MAGIC);
	sb.version = le32(JUKEFS_VERSION);
	sb.block_size = le32(bs);
	sb.ctime = le32(time(NULL));
	sb.nblocks = le32(nblocks);
	sb.meta_block = le32(meta_block);
	sb.meta_size = le32(meta_size);
	sb.meta_crc = le32(crc32(meta, meta_size));
	sb.ntracks = le32(ntracks);
	sb.nviews = le32(NVIEWS);
	sb.strtab_size = le32(strtab_size);

	/* and out it goes */
	fd = open(img, O_WRONLY | O_CREAT, 0644);
	if (fd < 0 || fstat(fd, &st) < 0)
		die("%s: %s", img, strerror(errno));
	if (S_ISBLK(st.st_mode)) {
		off_t dev = lseek(fd, 0, SEEK_END);

		if (dev < 0 || (unsigned long long)dev <
		    (unsigned long long)nblocks * bs)
			die("%s: device too small, need %llu bytes", img,
			    (unsigned long long)nblocks * bs);
		lseek(fd, 0, SEEK_SET);
	} else if (S_ISREG(st.st_mode) && ftruncate(fd, 0) < 0) {
		die("%s: %s", img, strerror(errno));
	}

	super = xmalloc(bs);
	memset(super, 0, bs);
	memcpy(super, &sb, sizeof(sb));
	write_all(fd, super, bs, img);
	free(super);
	for (i = 0; i < ntracks; i++)
		copy_file(fd, &tracks[i], bs, img);
	write_all(fd, meta, meta_size, img);
	write_zeros(fd, (bs - meta_size % bs) % bs, img);
	if (fsync(fd) < 0 && errno != EINVAL)
		die("%s: fsync: %s", img, strerror(errno));
	if (close(fd) < 0)
		die("%s: %s", img, strerror(errno));
	free(meta);

	if (verbose)
		printf("%s: %lu tracks, %u views, %u blocks of %u bytes "
		       "(%llu KB metadata)\n", img, (unsigned long)ntracks,
		       (unsigned)NVIEWS, nblocks, bs, meta_size / 1024);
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

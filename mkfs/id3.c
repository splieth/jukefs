/*
 * id3.c - id3v1, v2.3 and v2.4. only title, artist, album, genre, year
 * and track, always comes out as utf-8.
 *
 * cd: whoever came up with unsynchronisation, i hate you
 * TODO v2.2 (old itunes files). until then: v1 or the file name
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>

#include "id3.h"

#define ID3V2_MAX	(16 << 20)	/* no more than that, cover pictures are huge */

/* id3v1 genres + winamp extensions. it really whips the llama's ass */
static const char *const genres[] = {
	"Blues", "Classic Rock", "Country", "Dance", "Disco", "Funk",
	"Grunge", "Hip-Hop", "Jazz", "Metal", "New Age", "Oldies", "Other",
	"Pop", "R&B", "Rap", "Reggae", "Rock", "Techno", "Industrial",
	"Alternative", "Ska", "Death Metal", "Pranks", "Soundtrack",
	"Euro-Techno", "Ambient", "Trip-Hop", "Vocal", "Jazz+Funk", "Fusion",
	"Trance", "Classical", "Instrumental", "Acid", "House", "Game",
	"Sound Clip", "Gospel", "Noise", "AlternRock", "Bass", "Soul", "Punk",
	"Space", "Meditative", "Instrumental Pop", "Instrumental Rock",
	"Ethnic", "Gothic", "Darkwave", "Techno-Industrial", "Electronic",
	"Pop-Folk", "Eurodance", "Dream", "Southern Rock", "Comedy", "Cult",
	"Gangsta", "Top 40", "Christian Rap", "Pop/Funk", "Jungle",
	"Native American", "Cabaret", "New Wave", "Psychadelic", "Rave",
	"Showtunes", "Trailer", "Lo-Fi", "Tribal", "Acid Punk", "Acid Jazz",
	"Polka", "Retro", "Musical", "Rock & Roll", "Hard Rock",
	/* Winamp */
	"Folk", "Folk-Rock", "National Folk", "Swing", "Fast Fusion", "Bebob",
	"Latin", "Revival", "Celtic", "Bluegrass", "Avantgarde",
	"Gothic Rock", "Progressive Rock", "Psychedelic Rock",
	"Symphonic Rock", "Slow Rock", "Big Band", "Chorus", "Easy Listening",
	"Acoustic", "Humour", "Speech", "Chanson", "Opera", "Chamber Music",
	"Sonata", "Symphony", "Booty Bass", "Primus", "Porn Groove", "Satire",
	"Slow Jam", "Club", "Tango", "Samba", "Folklore", "Ballad",
	"Power Ballad", "Rhythmic Soul", "Freestyle", "Duet", "Punk Rock",
	"Drum Solo", "A capella", "Euro-House", "Dance Hall", "Goa",
	"Drum & Bass", "Club-House", "Hardcore", "Terror", "Indie", "BritPop",
	"Afro-Punk", "Polsk Punk", "Beat", "Christian Gangsta Rap",
	"Heavy Metal", "Black Metal", "Crossover", "Contemporary Christian",
	"Christian Rock", "Merengue", "Salsa", "Thrash Metal", "Anime", "JPop",
	"Synthpop",
};
#define NGENRES	(sizeof(genres) / sizeof(genres[0]))

static unsigned long be32(const unsigned char *p)
{
	return (unsigned long)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static unsigned long synchsafe(const unsigned char *p)
{
	return (p[0] & 0x7f) << 21 | (p[1] & 0x7f) << 14 |
	       (p[2] & 0x7f) << 7 | (p[3] & 0x7f);
}

static char *put_utf8(char *o, unsigned long c)
{
	if (c < 0x80) {
		*o++ = c;
	} else if (c < 0x800) {
		*o++ = 0xc0 | c >> 6;
		*o++ = 0x80 | (c & 0x3f);
	} else if (c < 0x10000) {
		*o++ = 0xe0 | c >> 12;
		*o++ = 0x80 | (c >> 6 & 0x3f);
		*o++ = 0x80 | (c & 0x3f);
	} else {
		*o++ = 0xf0 | c >> 18;
		*o++ = 0x80 | (c >> 12 & 0x3f);
		*o++ = 0x80 | (c >> 6 & 0x3f);
		*o++ = 0x80 | (c & 0x3f);
	}
	return o;
}

static int valid_utf8(const unsigned char *s, size_t len)
{
	size_t i = 0;

	while (i < len) {
		int n;

		if (s[i] < 0x80)
			n = 0;
		else if ((s[i] & 0xe0) == 0xc0 && s[i] >= 0xc2)
			n = 1;
		else if ((s[i] & 0xf0) == 0xe0)
			n = 2;
		else if ((s[i] & 0xf8) == 0xf0 && s[i] <= 0xf4)
			n = 3;
		else
			return 0;
		if (n > len - i - 1)
			return 0;
		for (i++; n > 0; n--, i++)
			if ((s[i] & 0xc0) != 0x80)
				return 0;
	}
	return 1;
}

char *id3_utf8(const unsigned char *s, size_t len)
{
	char *out, *o;
	size_t i;

	if (memchr(s, 0, len))
		len = (const unsigned char *)memchr(s, 0, len) - s;
	out = o = malloc(len * 2 + 1);
	if (!out)
		return NULL;
	if (valid_utf8(s, len)) {
		memcpy(out, s, len);
		o += len;
	} else {
		for (i = 0; i < len; i++)
			o = put_utf8(o, s[i]);
	}
	*o = '\0';
	return out;
}

static char *v1_field(const unsigned char *p, size_t len)
{
	char *s = id3_utf8(p, len);
	size_t n;

	if (!s)
		return NULL;
	for (n = strlen(s); n > 0 && s[n - 1] == ' '; n--)
		s[n - 1] = '\0';
	return s;
}

static void read_v1(int fd, struct id3_tags *t)
{
	unsigned char tag[128];
	off_t end = lseek(fd, 0, SEEK_END);

	if (end < 128 || pread(fd, tag, 128, end - 128) != 128 ||
	    memcmp(tag, "TAG", 3))
		return;
	set(&t->title, v1_field(tag + 3, 30));
	set(&t->artist, v1_field(tag + 33, 30));
	set(&t->album, v1_field(tag + 63, 30));
	if (!t->year) {
		char year[5];

		memcpy(year, tag + 93, 4);
		year[4] = '\0';
		t->year = atoi(year);
	}
	if (!t->trackno && tag[125] == 0 && tag[126] != 0)
		t->trackno = tag[126];
	if (tag[127] < NGENRES)
		set(&t->genre, strdup(genres[tag[127]]));
}

int id3_read(const char *path, struct id3_tags *t)
{
	int fd, err;

	memset(t, 0, sizeof(*t));
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	err = read_v2(fd, t);
	if (!err)
		read_v1(fd, t);
	close(fd);
	if (t->year < 0 || t->year > 9999)
		t->year = 0;
	if (t->trackno < 0 || t->trackno > 9999)
		t->trackno = 0;
	return err;
}

void id3_free(struct id3_tags *t)
{
	free(t->artist);
	free(t->album);
	free(t->title);
	free(t->genre);
	memset(t, 0, sizeof(*t));
}

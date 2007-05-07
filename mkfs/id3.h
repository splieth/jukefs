/* id3.h - read id3, only what we need */
#ifndef _ID3_H
#define _ID3_H

#include <stddef.h>

struct id3_tags {
	char	*artist;	/* utf-8, malloc'ed, NULL = missing */
	char	*album;
	char	*title;
	char	*genre;
	int	year;		/* 0 = missing */
	int	trackno;
};

/* v2 beats v1. 0 or -1 */
int id3_read(const char *path, struct id3_tags *t);
void id3_free(struct id3_tags *t);

/* valid utf-8 stays, everything else is latin-1, whatever */
char *id3_utf8(const unsigned char *s, size_t len);

#endif /* _ID3_H */

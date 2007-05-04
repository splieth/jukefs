/*
 * jukefs_fs.h - on-disk stuff, shared by the kernel and mkfs.
 *
 * TODO write the format down properly (cd). until then:
 *
 *   block 0         superblock, rest of the block is zeros
 *   block 1 ..      the mp3s, each in one piece from a block boundary
 *   meta_block ..   metadata (see below), at the very end so mkfs can
 *                   just write the files out one after another
 *
 * everything little endian, block size 512 to 4096 (max PAGE_SIZE).
 *
 * every view is a permutation of all track ids, sorted by
 * (str[key[0]], ..., str[key[depth]]), bytewise like memcmp, and the tuple
 * is unique. so every dir is one contiguous piece of the index.
 * each string is in the strtab exactly once: same offset = same text, the
 * kernel only groups by offset.
 */
#ifndef _JUKEFS_FS_H
#define _JUKEFS_FS_H

#include <linux/types.h>

#define JUKEFS_MAGIC		0x454b554a	/* "JUKE" in a hexdump */
#define JUKEFS_VERSION		1

#define JUKEFS_MIN_BLOCK	512
#define JUKEFS_MAX_BLOCK	4096
#define JUKEFS_MAXNAME		255	/* names: not empty, no '/', no leading dot */

/* string fields per track */
#define JUKEFS_F_ARTIST		0
#define JUKEFS_F_ALBUM		1
#define JUKEFS_F_TITLE		2
#define JUKEFS_F_GENRE		3
#define JUKEFS_F_YEAR		4
#define JUKEFS_F_LEAF		5	/* "NN - Title.mp3", unique per album */
#define JUKEFS_F_FLAT		6	/* "Artist - Title.mp3", unique */
#define JUKEFS_NFIELDS		7

#define JUKEFS_MAX_DEPTH	3
#define JUKEFS_MAX_VIEWS	16
#define JUKEFS_MAX_TRACKS	(1UL << 25)

/*
 * inode numbers aren't stored anywhere, we compute them:
 *   1          root
 *   2 + id     track
 *   bit 31     dir: view (4) | level (2) | first pos of the run (25)
 * 25 bits of pos = 33 million tracks, good enough
 */
#define JUKEFS_ROOT_INO		1UL
#define JUKEFS_TRACK_INO(id)	(2UL + (id))
#define JUKEFS_DIR_FLAG		0x80000000UL
#define JUKEFS_DIR_INO(v, l, p)	(JUKEFS_DIR_FLAG | ((unsigned long)(v) << 27) | \
				 ((unsigned long)(l) << 25) | (p))
#define JUKEFS_INO_VIEW(ino)	(((ino) >> 27) & 0xf)
#define JUKEFS_INO_LEVEL(ino)	(((ino) >> 25) & 0x3)
#define JUKEFS_INO_POS(ino)	((ino) & 0x1ffffff)

struct jukefs_super {
	__le32	magic;
	__le32	version;
	__le32	block_size;
	__le32	ctime;
	__le32	nblocks;	/* size in blocks */
	__le32	meta_block;	/* metadata starts here */
	__le32	meta_size;	/* in bytes */
	__le32	meta_crc;	/* crc32 over the metadata */
	__le32	ntracks;
	__le32	nviews;
	__le32	strtab_size;
};

struct jukefs_track {
	__le32	start;		/* first data block */
	__le32	size;		/* bytes */
	__le32	mtime;
	__le32	trackno;
	__le32	str[JUKEFS_NFIELDS];	/* offsets into the strtab */
};

struct jukefs_view {
	__le32	name;		/* strtab offset */
	__le32	depth;		/* how many dir levels below */
	__le32	key[JUKEFS_MAX_DEPTH + 1];	/* which field on which level */
};

/*
 * metadata from meta_block on, no gaps:
 *   struct jukefs_track tracks[ntracks];		44 bytes
 *   struct jukefs_view  views[nviews];		24 bytes, sorted by name
 *   __le32              index[nviews][ntracks];
 *   char                strtab[strtab_size];	last byte is '\0'
 * so meta_size = ntracks * 44 + nviews * 24 + nviews * ntracks * 4 +
 * strtab_size, or the kernel won't mount it.
 */

#endif /* _JUKEFS_FS_H */

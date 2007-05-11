/*
 * jukefs - mp3s sorted by their tags, as a file system
 *
 * read-only. mkfs.jukefs builds the image, nothing gets written here.
 * directories don't exist on disk at all: every view is a sorted list of
 * track ids and a dir is just a piece of it (a "run"). the inode number
 * says which view, which level and where the run starts, that's all
 * read_inode needs. format: jukefs_fs.h
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/pagemap.h>
#include <linux/buffer_head.h>
#include <linux/mpage.h>
#include <linux/vmalloc.h>
#include <linux/slab.h>
#include <linux/statfs.h>
#include <linux/string.h>
#include <linux/crc32.h>
#include <linux/sched.h>

#include "jukefs_fs.h"

static int __init init_jukefs_fs(void)
{
	return register_filesystem(&jukefs_fs_type);
}

static void __exit exit_jukefs_fs(void)
{
	unregister_filesystem(&jukefs_fs_type);
}

module_init(init_jukefs_fs);
module_exit(exit_jukefs_fs);

MODULE_AUTHOR("Matthias (ms) & Christian (cd)");
MODULE_DESCRIPTION("jukefs: read-only file system for tagged MP3 collections");
/* we don't care about licenses, but without this insmod whines about "tainted" */
MODULE_LICENSE("GPL");

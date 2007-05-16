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

struct jukefs_sb_info {
	void			*meta;		/* all of it, in one piece */
	struct jukefs_track	*tracks;
	struct jukefs_view	*views;
	__le32			*index;
	const char		*strtab;
	u32			ntracks;
	u32			nviews;
	u32			strtab_size;
	u32			nblocks;
	u32			ctime;
};

/* a dir = run [start, end). for the root the entries are the views */
struct jk_dir {
	int		root;
	int		leaf;		/* entries are tracks */
	unsigned int	view;
	unsigned int	level;
	u32		start;
	u32		end;
};

static struct super_operations jukefs_sops;
static struct inode_operations jukefs_dir_iops;
static const struct file_operations jukefs_dir_fops;
static const struct address_space_operations jukefs_aops;

static inline struct jukefs_sb_info *JUKEFS_SB(struct super_block *sb)
{
	return sb->s_fs_info;
}

static inline const char *jk_str(struct jukefs_sb_info *sbi, u32 off)
{
	return sbi->strtab + off;
}

static inline unsigned int jk_depth(struct jukefs_sb_info *sbi, unsigned int v)
{
	return le32_to_cpu(sbi->views[v].depth);
}

static inline u32 jk_id(struct jukefs_sb_info *sbi, unsigned int v, u32 pos)
{
	return le32_to_cpu(sbi->index[v * sbi->ntracks + pos]);
}

/* strtab offset of the key on level l at position pos */
static inline u32 jk_key(struct jukefs_sb_info *sbi, unsigned int v,
			 unsigned int l, u32 pos)
{
	u32 field = le32_to_cpu(sbi->views[v].key[l]);

	return le32_to_cpu(sbi->tracks[jk_id(sbi, v, pos)].str[field]);
}

/*
 * like memcmp, UNSIGNED. the kernel strcmp is signed on some archs and
 * then all the umlaut bands suddenly sort before ABBA. cost us an evening
 */
static int jk_cmp(const char *str, const unsigned char *name, unsigned int len)
{
	const unsigned char *s = (const unsigned char *)str;
	unsigned int i;

	for (i = 0; i < len; i++)
		if (s[i] != name[i])
			return s[i] - name[i];
	return s[i] != 0;
}

static int jk_same(struct jukefs_sb_info *sbi, unsigned int v, unsigned int n,
		   u32 a, u32 b)
{
	unsigned int l;

	for (l = 0; l < n; l++)
		if (jk_key(sbi, v, l, a) != jk_key(sbi, v, l, b))
			return 0;
	return 1;
}

/* end of the run, binary search */
static u32 jk_run_end(struct jukefs_sb_info *sbi, unsigned int v,
		      unsigned int n, u32 pos)
{
	u32 lo = pos + 1, hi = sbi->ntracks;

	if (n == 0)
		return sbi->ntracks;
	while (lo < hi) {
		u32 mid = lo + (hi - lo) / 2;

		if (jk_same(sbi, v, n, mid, pos))
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

/* and the start */
static u32 jk_run_start(struct jukefs_sb_info *sbi, unsigned int v,
			unsigned int n, u32 pos)
{
	u32 lo = 0, hi = pos;

	while (lo < hi) {
		u32 mid = lo + (hi - lo) / 2;

		if (jk_same(sbi, v, n, mid, pos))
			hi = mid;
		else
			lo = mid + 1;
	}
	return lo;
}

static void jk_dir(struct jukefs_sb_info *sbi, unsigned long ino,
		   struct jk_dir *d)
{
	if (ino == JUKEFS_ROOT_INO) {
		d->root = 1;
		d->leaf = 0;
		d->view = d->level = 0;
		d->start = 0;
		d->end = sbi->nviews;
		return;
	}
	d->root = 0;
	d->view = JUKEFS_INO_VIEW(ino);
	d->level = JUKEFS_INO_LEVEL(ino);
	d->start = JUKEFS_INO_POS(ino);
	d->end = jk_run_end(sbi, d->view, d->level, d->start);
	d->leaf = d->level == jk_depth(sbi, d->view);
}

static inline const char *jk_name(struct jukefs_sb_info *sbi,
				  struct jk_dir *d, u32 pos)
{
	if (d->root)
		return jk_str(sbi, le32_to_cpu(sbi->views[pos].name));
	return jk_str(sbi, jk_key(sbi, d->view, d->level, pos));
}

static unsigned long jk_ino(struct jukefs_sb_info *sbi, struct jk_dir *d,
			    u32 pos)
{
	if (d->root)
		return JUKEFS_DIR_INO(pos, 0, 0);
	if (d->leaf)
		return JUKEFS_TRACK_INO(jk_id(sbi, d->view, pos));
	return JUKEFS_DIR_INO(d->view, d->level + 1, pos);
}

static u32 jk_next(struct jukefs_sb_info *sbi, struct jk_dir *d, u32 pos)
{
	if (d->root || d->leaf)
		return pos + 1;
	return jk_run_end(sbi, d->view, d->level + 1, pos);
}

static unsigned long jk_parent(struct jukefs_sb_info *sbi, unsigned long ino)
{
	unsigned int v = JUKEFS_INO_VIEW(ino), l = JUKEFS_INO_LEVEL(ino);

	if (ino == JUKEFS_ROOT_INO || l == 0)
		return JUKEFS_ROOT_INO;
	return JUKEFS_DIR_INO(v, l - 1,
			      jk_run_start(sbi, v, l - 1, JUKEFS_INO_POS(ino)));
}

/* does that dir even exist? */
static int jk_dir_ok(struct jukefs_sb_info *sbi, unsigned long ino)
{
	unsigned int v = JUKEFS_INO_VIEW(ino), l = JUKEFS_INO_LEVEL(ino);
	u32 pos = JUKEFS_INO_POS(ino);

	if (ino == JUKEFS_ROOT_INO)
		return 1;
	if (!(ino & JUKEFS_DIR_FLAG) || v >= sbi->nviews ||
	    l > jk_depth(sbi, v))
		return 0;
	if (l == 0)
		return pos == 0;
	return pos < sbi->ntracks && jk_run_start(sbi, v, l, pos) == pos;
}

/* ---- inodes ---- */

static void jukefs_read_inode(struct inode *inode)
{
	struct jukefs_sb_info *sbi = JUKEFS_SB(inode->i_sb);
	unsigned long ino = inode->i_ino;

	inode->i_uid = 0;	/* TODO uid/gid as mount options */
	inode->i_gid = 0;
	inode->i_mtime.tv_sec = sbi->ctime;
	inode->i_mtime.tv_nsec = 0;

	if (ino >= JUKEFS_TRACK_INO(0) && ino < JUKEFS_TRACK_INO(sbi->ntracks)) {
		struct jukefs_track *t = &sbi->tracks[ino - JUKEFS_TRACK_INO(0)];
		u32 size = le32_to_cpu(t->size);

		inode->i_mode = S_IFREG | S_IRUGO;
		inode->i_nlink = sbi->nviews;
		inode->i_size = size;
		inode->i_blocks = (((u64)size + inode->i_sb->s_blocksize - 1) &
				   ~(u64)(inode->i_sb->s_blocksize - 1)) >> 9;
		inode->i_mtime.tv_sec = le32_to_cpu(t->mtime);
		inode->i_fop = &generic_ro_fops;
		inode->i_data.a_ops = &jukefs_aops;
	} else if (jk_dir_ok(sbi, ino)) {
		struct jk_dir d;
		u32 pos, n = 0;

		jk_dir(sbi, ino, &d);
		for (pos = d.start; pos < d.end; pos = jk_next(sbi, &d, pos))
			n++;
		inode->i_mode = S_IFDIR | S_IRUGO | S_IXUGO;
		inode->i_nlink = d.leaf ? 2 : 2 + n;
		inode->i_size = n;
		inode->i_op = &jukefs_dir_iops;
		inode->i_fop = &jukefs_dir_fops;
	} else {
		make_bad_inode(inode);
		return;
	}
	inode->i_atime = inode->i_ctime = inode->i_mtime;
}

/* files are contiguous, so this is one addition. cd says it's the nicest
 * function in the whole module */
static int jukefs_get_block(struct inode *inode, sector_t iblock,
			    struct buffer_head *bh, int create)
{
	struct jukefs_sb_info *sbi = JUKEFS_SB(inode->i_sb);
	struct jukefs_track *t = &sbi->tracks[inode->i_ino - JUKEFS_TRACK_INO(0)];
	sector_t nblocks;

	if (create)
		return -EROFS;
	nblocks = ((u64)le32_to_cpu(t->size) + inode->i_sb->s_blocksize - 1) >>
		  inode->i_blkbits;
	if (iblock < nblocks)	/* past EOF: stays unmapped, gets zeroed */
		map_bh(bh, inode->i_sb, le32_to_cpu(t->start) + iblock);
	return 0;
}

static int jukefs_readpage(struct file *file, struct page *page)
{
	return mpage_readpage(page, jukefs_get_block);
}

static int jukefs_readpages(struct file *file, struct address_space *mapping,
			    struct list_head *pages, unsigned nr_pages)
{
	return mpage_readpages(mapping, pages, nr_pages, jukefs_get_block);
}

static const struct address_space_operations jukefs_aops = {
	.readpage	= jukefs_readpage,
	.readpages	= jukefs_readpages,
	.sync_page	= block_sync_page,
};

/* ---- dirs ---- */

static int jukefs_readdir(struct file *filp, void *dirent, filldir_t filldir)
{
	struct inode *dir = filp->f_dentry->d_inode;
	struct jukefs_sb_info *sbi = JUKEFS_SB(dir->i_sb);
	struct jk_dir d;
	u32 pos, next;

	if (filp->f_pos == 0) {
		if (filldir(dirent, ".", 1, 0, dir->i_ino, DT_DIR) < 0)
			return 0;
		filp->f_pos = 1;
	}
	if (filp->f_pos == 1) {
		if (filldir(dirent, "..", 2, 1, jk_parent(sbi, dir->i_ino),
			    DT_DIR) < 0)
			return 0;
		filp->f_pos = 2;
	}

	jk_dir(sbi, dir->i_ino, &d);
	if (filp->f_pos - 2 >= d.end - d.start)
		return 0;

	for (pos = d.start + filp->f_pos - 2; pos < d.end; pos = next) {
		const char *name = jk_name(sbi, &d, pos);

		next = jk_next(sbi, &d, pos);
		/* filldir wants the offset of THIS entry, not the next one.
		 * no idea why, it's not written down anywhere. works though */
		if (filldir(dirent, name, strlen(name), filp->f_pos,
			    jk_ino(sbi, &d, pos), d.leaf ? DT_REG : DT_DIR) < 0)
			break;
		filp->f_pos += next - pos;
	}
	return 0;
}

/* mkfs sorted everything, so binary search */
static struct dentry *jukefs_lookup(struct inode *dir, struct dentry *dentry,
				    struct nameidata *nd)
{
	struct jukefs_sb_info *sbi = JUKEFS_SB(dir->i_sb);
	const unsigned char *name = dentry->d_name.name;
	unsigned int len = dentry->d_name.len;
	struct inode *inode = NULL;
	struct jk_dir d;
	u32 lo, hi;

	if (len > JUKEFS_MAXNAME)
		return ERR_PTR(-ENAMETOOLONG);

	jk_dir(sbi, dir->i_ino, &d);
	lo = d.start;
	hi = d.end;
	while (lo < hi) {
		u32 mid = lo + (hi - lo) / 2;

		if (jk_cmp(jk_name(sbi, &d, mid), name, len) < 0)
			lo = mid + 1;
		else
			hi = mid;
	}

	if (lo < d.end && jk_cmp(jk_name(sbi, &d, lo), name, len) == 0) {
		inode = iget(dir->i_sb, jk_ino(sbi, &d, lo));
		if (!inode)
			return ERR_PTR(-ENOMEM);
	}
	/* d_add with a NULL inode means "doesn't exist" and the dcache
	 * remembers that. looks broken, but everybody does it */
	d_add(dentry, inode);
	return NULL;
}

static const struct file_operations jukefs_dir_fops = {
	.read		= generic_read_dir,
	.readdir	= jukefs_readdir,
};

static struct inode_operations jukefs_dir_iops = {
	.lookup		= jukefs_lookup,
};

/* ---- superblock & co ---- */

static int jk_name_ok(const char *s)
{
	size_t len = strnlen(s, JUKEFS_MAXNAME + 1);

	return len > 0 && len <= JUKEFS_MAXNAME && s[0] != '.' &&
	       !memchr(s, '/', len);
}

/* < 0 if a comes before b. 0 means broken: a duplicate, or a string that
 * is in the strtab twice (then grouping by offset doesn't work) */
static int jk_order(struct jukefs_sb_info *sbi, unsigned int v, u32 a, u32 b)
{
	unsigned int l;

	for (l = 0; l <= jk_depth(sbi, v); l++) {
		u32 x = jk_key(sbi, v, l, a), y = jk_key(sbi, v, l, b);
		const char *ys = jk_str(sbi, y);

		if (x != y)
			return jk_cmp(jk_str(sbi, x),
				      (const unsigned char *)ys, strlen(ys));
	}
	return 0;
}

/* check everything once, after that we trust the thing blindly */
static int jukefs_check(struct super_block *sb, struct jukefs_sb_info *sbi)
{
	u32 i, v, l, pos;

	if (sbi->strtab[sbi->strtab_size - 1] != '\0')
		return -EINVAL;

	for (i = 0; i < sbi->ntracks; i++) {
		struct jukefs_track *t = &sbi->tracks[i];
		u32 start = le32_to_cpu(t->start);
		u64 blocks = ((u64)le32_to_cpu(t->size) + sb->s_blocksize - 1) >>
			     sb->s_blocksize_bits;

		if (start == 0 || start > sbi->nblocks ||
		    blocks > sbi->nblocks - start)
			return -EINVAL;
		for (l = 0; l < JUKEFS_NFIELDS; l++)
			if (le32_to_cpu(t->str[l]) >= sbi->strtab_size)
				return -EINVAL;
	}

	for (v = 0; v < sbi->nviews; v++) {
		struct jukefs_view *vw = &sbi->views[v];
		u32 vname = le32_to_cpu(vw->name);

		if (vname >= sbi->strtab_size || !jk_name_ok(jk_str(sbi, vname)))
			return -EINVAL;
		if (v > 0) {	/* or lookup in the root breaks */
			const char *prev = jk_str(sbi,
					le32_to_cpu(sbi->views[v - 1].name));
			const char *cur = jk_str(sbi, vname);

			if (jk_cmp(prev, (const unsigned char *)cur,
				   strlen(cur)) >= 0)
				return -EINVAL;
		}
		if (jk_depth(sbi, v) > JUKEFS_MAX_DEPTH)
			return -EINVAL;
		for (l = 0; l <= jk_depth(sbi, v); l++)
			if (le32_to_cpu(vw->key[l]) >= JUKEFS_NFIELDS)
				return -EINVAL;

		for (pos = 0; pos < sbi->ntracks; pos++) {
			if (jk_id(sbi, v, pos) >= sbi->ntracks)
				return -EINVAL;
			for (l = 0; l <= jk_depth(sbi, v); l++)
				if (!jk_name_ok(jk_str(sbi, jk_key(sbi, v, l, pos))))
					return -EINVAL;
			if (pos > 0 && jk_order(sbi, v, pos - 1, pos) >= 0)
				return -EINVAL;
			if ((pos & 1023) == 0)
				cond_resched();
		}
	}
	return 0;
}

/* all metadata into ram, that's 2 to 3 MB for 20000 tracks. cramfs reads
 * from disk every time */
static int jukefs_load_meta(struct super_block *sb, struct jukefs_sb_info *sbi,
			    u32 block, u32 size, u32 crc)
{
	char *p;
	u32 done, n;

	p = vmalloc(size);
	if (!p)
		return -ENOMEM;
	sbi->meta = p;

	for (done = 0; done < size; done += n) {
		struct buffer_head *bh = sb_bread(sb, block++);

		if (!bh)
			return -EIO;
		n = min_t(u32, size - done, sb->s_blocksize);
		memcpy(p + done, bh->b_data, n);
		brelse(bh);
	}
	if ((crc32_le(~0, p, size) ^ ~0) != crc)
		return -EINVAL;

	/* wtf, why does this work with a pointer? -> + ntracks counts in
	 * structs, not bytes. there was a * sizeof in here first and then
	 * everything was broken (ms) */
	sbi->tracks = sbi->meta;
	sbi->views = (struct jukefs_view *)(sbi->tracks + sbi->ntracks);
	sbi->index = (__le32 *)(sbi->views + sbi->nviews);
	sbi->strtab = (const char *)(sbi->index + sbi->nviews * sbi->ntracks);
	return 0;
}

static int jukefs_fill_super(struct super_block *sb, void *data, int silent)
{
	struct jukefs_sb_info *sbi;
	struct jukefs_super *ds;
	struct buffer_head *bh;
	struct inode *root;
	u32 bs, version, meta_block, meta_size, meta_crc;
	u64 want, dev_blocks;
	int err = -EINVAL;

	sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
	if (!sbi)
		return -ENOMEM;
	sb->s_fs_info = sbi;
	sb->s_flags |= MS_RDONLY;

	if (!sb_min_blocksize(sb, JUKEFS_MIN_BLOCK))
		goto out;
	bh = sb_bread(sb, 0);
	if (!bh) {
		err = -EIO;
		goto out;
	}
	ds = (struct jukefs_super *)bh->b_data;
	if (le32_to_cpu(ds->magic) != JUKEFS_MAGIC) {
		brelse(bh);
		if (!silent)
			printk(KERN_ERR "jukefs: no jukefs image on %s\n",
			       sb->s_id);
		goto out;
	}
	version = le32_to_cpu(ds->version);
	bs = le32_to_cpu(ds->block_size);
	sbi->ctime = le32_to_cpu(ds->ctime);
	sbi->nblocks = le32_to_cpu(ds->nblocks);
	meta_block = le32_to_cpu(ds->meta_block);
	meta_size = le32_to_cpu(ds->meta_size);
	meta_crc = le32_to_cpu(ds->meta_crc);
	sbi->ntracks = le32_to_cpu(ds->ntracks);
	sbi->nviews = le32_to_cpu(ds->nviews);
	sbi->strtab_size = le32_to_cpu(ds->strtab_size);
	brelse(bh);

	if (version != JUKEFS_VERSION) {
		printk(KERN_ERR "jukefs: %s: unsupported version %u\n",
		       sb->s_id, version);
		goto out;
	}
	if (bs < JUKEFS_MIN_BLOCK || bs > PAGE_CACHE_SIZE || (bs & (bs - 1)) ||
	    !sb_set_blocksize(sb, bs)) {
		printk(KERN_ERR "jukefs: %s: unsupported block size %u\n",
		       sb->s_id, bs);
		goto out;
	}

	dev_blocks = i_size_read(sb->s_bdev->bd_inode) >> sb->s_blocksize_bits;
	want = (u64)sbi->ntracks * sizeof(struct jukefs_track) +
	       (u64)sbi->nviews * sizeof(struct jukefs_view) +
	       (u64)sbi->nviews * sbi->ntracks * sizeof(__le32) +
	       sbi->strtab_size;
	if (sbi->nblocks > dev_blocks || sbi->ntracks >= JUKEFS_MAX_TRACKS ||
	    sbi->nviews == 0 || sbi->nviews > JUKEFS_MAX_VIEWS ||
	    sbi->strtab_size == 0 || want != meta_size || meta_block == 0 ||
	    meta_block > sbi->nblocks ||
	    (((u64)meta_size + bs - 1) >> sb->s_blocksize_bits) >
	    sbi->nblocks - meta_block) {
		printk(KERN_ERR "jukefs: %s: bad superblock\n", sb->s_id);
		goto out;
	}

	err = jukefs_load_meta(sb, sbi, meta_block, meta_size, meta_crc);
	if (!err)
		err = jukefs_check(sb, sbi);
	if (err) {
		printk(KERN_ERR "jukefs: %s: corrupt metadata\n", sb->s_id);
		goto out;
	}

	sb->s_magic = JUKEFS_MAGIC;
	sb->s_op = &jukefs_sops;
	sb->s_maxbytes = 0xffffffff;
	root = iget(sb, JUKEFS_ROOT_INO);
	if (!root) {
		err = -ENOMEM;
		goto out;
	}
	sb->s_root = d_alloc_root(root);
	if (!sb->s_root) {
		iput(root);
		err = -ENOMEM;
		goto out;
	}
	printk(KERN_INFO "jukefs: %s: %u tracks, %u views\n",
	       sb->s_id, sbi->ntracks, sbi->nviews);
	return 0;

out:
	vfree(sbi->meta);
	kfree(sbi);
	sb->s_fs_info = NULL;
	return err;
}

static void jukefs_put_super(struct super_block *sb)
{
	struct jukefs_sb_info *sbi = JUKEFS_SB(sb);

	vfree(sbi->meta);
	kfree(sbi);
	sb->s_fs_info = NULL;
}

static int jukefs_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct super_block *sb = dentry->d_sb;
	struct jukefs_sb_info *sbi = JUKEFS_SB(sb);

	buf->f_type = JUKEFS_MAGIC;
	buf->f_bsize = sb->s_blocksize;
	buf->f_blocks = sbi->nblocks;
	buf->f_bfree = buf->f_bavail = buf->f_ffree = 0;
	buf->f_files = sbi->ntracks;
	buf->f_namelen = JUKEFS_MAXNAME;
	return 0;
}

static int jukefs_remount(struct super_block *sb, int *flags, char *data)
{
	*flags |= MS_RDONLY;
	return 0;
}

static struct super_operations jukefs_sops = {
	.read_inode	= jukefs_read_inode,
	.put_super	= jukefs_put_super,
	.statfs		= jukefs_statfs,
	.remount_fs	= jukefs_remount,
};

static int jukefs_get_sb(struct file_system_type *fs_type, int flags,
			 const char *dev_name, void *data, struct vfsmount *mnt)
{
	return get_sb_bdev(fs_type, flags, dev_name, data, jukefs_fill_super,
			   mnt);
}

static struct file_system_type jukefs_fs_type = {
	.owner		= THIS_MODULE,
	.name		= "jukefs",
	.get_sb		= jukefs_get_sb,
	.kill_sb	= kill_block_super,
	.fs_flags	= FS_REQUIRES_DEV,
};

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

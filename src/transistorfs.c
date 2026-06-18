#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kstrtox.h>
#include <linux/limits.h>
#include <linux/module.h>
#include <linux/mount.h>
#include <linux/pagemap.h>
#include <linux/parser.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#define TFS_NAME "transistorfs"
#define TFS_MAGIC 0x74726673
#define TFS_MAX_FILES 256
#define TFS_MAX_NAME 128
#define TFS_MAX_DATA 512

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Virtual transistor model filesystem");

struct transistor_model {
	const char *name;
	long max_collector_current_ma;
	long max_base_current_ma;
	long max_voltage_mv;
	long max_power_mw;
	long gain;
};

static const struct transistor_model tfs_models[] = {
	{ "2N2222", 800, 50, 40000, 625, 100 },
	{ "BC547", 100, 5, 45000, 500, 200 },
	{ "KT315", 100, 5, 25000, 150, 50 },
	{ "BD139", 1500, 100, 80000, 12500, 63 },
};

struct tfs_entry {
	bool used;
	bool is_readonly;
	bool is_state;
	unsigned long ino;
	char name[TFS_MAX_NAME];
	char data[TFS_MAX_DATA];
	size_t size;
	const struct transistor_model *model;
	struct tfs_entry *state_peer;
};

struct tfs_sb_info {
	struct mutex lock;
	unsigned long next_ino;
	struct tfs_entry entries[TFS_MAX_FILES];
};

static const char *tfs_readme =
"transistorfs usage:\n"
"1) Create files MODEL or MODEL-N in root directory.\n"
"2) MODEL must match a known transistor model in kernel code.\n"
"3) Write exactly one line: Uc Ic Ub Ib\n"
"   where voltages are in volts and currents are in amperes.\n"
"4) If the line is valid, filesystem creates MODEL.state or MODEL-N.state\n"
"   with emitter current in amperes.\n"
"5) README is read-only and immutable.\n";

static struct tfs_sb_info *tfs_sbi(struct super_block *sb)
{
	return sb->s_fs_info;
}

static struct inode *tfs_get_inode(struct super_block *sb, umode_t mode,
				   struct tfs_entry *entry);

static const struct transistor_model *tfs_find_model(const char *name)
{
	size_t i;
	for (i = 0; i < ARRAY_SIZE(tfs_models); i++) {
		if (!strcmp(tfs_models[i].name, name))
			return &tfs_models[i];
	}
	return NULL;
}

static bool tfs_is_valid_suffix(const char *s)
{
	unsigned long long n = 0;
	if (!s || !*s)
		return false;
	while (*s) {
		if (*s < '0' || *s > '9')
			return false;
		n = n * 10 + (*s - '0');
		if (n > INT_MAX)
			return false;
		s++;
	}
	return n >= 1;
}

static const struct transistor_model *tfs_validate_data_name(const char *name)
{
	char model[TFS_MAX_NAME];
	char *dash;
	strscpy(model, name, sizeof(model));
	dash = strchr(model, '-');
	if (dash) {
		*dash = '\0';
		if (!tfs_is_valid_suffix(dash + 1))
			return NULL;
	}
	if (!strcmp(model, "README"))
		return NULL;
	if (strstr(name, ".state"))
		return NULL;
	return tfs_find_model(model);
}

static struct tfs_entry *tfs_find_entry_locked(struct tfs_sb_info *sbi, const char *name)
{
	int i;
	for (i = 0; i < TFS_MAX_FILES; i++) {
		if (sbi->entries[i].used && !strcmp(sbi->entries[i].name, name))
			return &sbi->entries[i];
	}
	return NULL;
}

static struct tfs_entry *tfs_alloc_entry_locked(struct tfs_sb_info *sbi)
{
	int i;
	for (i = 0; i < TFS_MAX_FILES; i++) {
		if (!sbi->entries[i].used) {
			sbi->entries[i].used = true;
			sbi->entries[i].ino = sbi->next_ino++;
			return &sbi->entries[i];
		}
	}
	return NULL;
}

static int tfs_parse_milli(const char *s, long *out)
{
	long whole = 0, frac = 0, frac_scale = 100;
	bool neg = false;

	if (!s || !*s)
		return -EINVAL;
	if (*s == '-') {
		neg = true;
		s++;
	}
	if (!*s)
		return -EINVAL;

	while (*s && *s != '.') {
		if (*s < '0' || *s > '9')
			return -EINVAL;
		whole = whole * 10 + (*s - '0');
		s++;
	}
	if (*s == '.') {
		s++;
		while (*s && frac_scale > 0) {
			if (*s < '0' || *s > '9')
				return -EINVAL;
			frac += (*s - '0') * frac_scale;
			frac_scale /= 10;
			s++;
		}
		/* reject precision finer than 3 decimal places */
		if (*s)
			return -EINVAL;
	}
	*out = whole * 1000 + frac;
	if (neg)
		*out = -*out;
	return 0;
}

static bool tfs_parse_input(const char *buf, size_t len,
			    long *uc_mv, long *ic_ma, long *ub_mv, long *ib_ma)
{
	char *tmp;
	char *p;
	char *tok;
	long vals[4];
	int i;

	if (!len || len >= TFS_MAX_DATA)
		return false;
	tmp = kmemdup_nul(buf, len, GFP_KERNEL);
	if (!tmp)
		return false;
	p = strim(tmp);

	for (i = 0; i < 4; i++) {
		tok = strsep(&p, " \t");
		while (tok && !*tok)
			tok = strsep(&p, " \t");
		if (!tok || tfs_parse_milli(tok, &vals[i]))
			goto bad;
	}
	if (p) {
		tok = strim(p);
		if (*tok)
			goto bad;
	}

	*uc_mv = vals[0];
	*ic_ma = vals[1];
	*ub_mv = vals[2];
	*ib_ma = vals[3];
	kfree(tmp);
	return true;
bad:
	kfree(tmp);
	return false;
}

static void tfs_drop_entry_locked(struct tfs_entry *e)
{
	memset(e, 0, sizeof(*e));
}

static int tfs_publish_entry(struct super_block *sb, struct tfs_entry *entry, umode_t mode)
{
	struct qstr qname = QSTR_INIT(entry->name, strlen(entry->name));
	struct dentry *existing;
	struct dentry *dentry;
	struct inode *inode;

	if (!sb->s_root)
		return -EINVAL;

	existing = d_lookup(sb->s_root, &qname);
	if (existing) {
		if (!d_is_negative(existing)) {
			dput(existing);
			return 0;
		}

		inode = tfs_get_inode(sb, mode, entry);
		if (!inode) {
			dput(existing);
			return -ENOMEM;
		}

		d_instantiate(existing, inode);
		dput(existing);
		return 0;
	}

	dentry = d_alloc_name(sb->s_root, entry->name);
	if (!dentry)
		return -ENOMEM;

	inode = tfs_get_inode(sb, mode, entry);
	if (!inode) {
		dput(dentry);
		return -ENOMEM;
	}

	d_add(dentry, inode);
	dput(dentry);
	return 0;
}

static void tfs_update_state_locked(struct super_block *sb, struct tfs_entry *data)
{
	struct tfs_sb_info *sbi = tfs_sbi(sb);
	struct tfs_entry *state = data->state_peer;
	char state_name[TFS_MAX_NAME];
	long uc_mv, ic_ma, ub_mv, ib_ma;
	long ie_ma;

	if (!data->model)
		goto invalidate;
	if (!tfs_parse_input(data->data, data->size, &uc_mv, &ic_ma, &ub_mv, &ib_ma))
		goto invalidate;
	if (uc_mv < 0 || ub_mv < 0 || ic_ma < 0 || ib_ma < 0)
		goto invalidate;
	if (uc_mv > data->model->max_voltage_mv || ub_mv > data->model->max_voltage_mv)
		goto invalidate;
	if (ic_ma > data->model->max_collector_current_ma || ib_ma > data->model->max_base_current_ma)
		goto invalidate;
	/* (mV * mA) / 1000 = mW */
	if ((uc_mv * ic_ma) / 1000 > data->model->max_power_mw)
		goto invalidate;

	ie_ma = ic_ma + ib_ma;
	if (!state) {
		state = tfs_alloc_entry_locked(sbi);
		if (!state)
			return;
		snprintf(state_name, sizeof(state_name), "%s.state", data->name);
		strscpy(state->name, state_name, sizeof(state->name));
			state->is_readonly = true;
			state->is_state = true;
			state->model = data->model;
			state->state_peer = data;
			data->state_peer = state;
			if (tfs_publish_entry(sb, state, 0444)) {
				data->state_peer = NULL;
				tfs_drop_entry_locked(state);
				return;
			}
		}
	state->size = scnprintf(state->data, sizeof(state->data), "%ld.%03ld\n",
				ie_ma / 1000, ie_ma % 1000);
	return;

invalidate:
	if (state) {
		data->state_peer = NULL;
		tfs_drop_entry_locked(state);
	}
}

static ssize_t tfs_file_read(struct file *filp, char __user *buf, size_t len, loff_t *ppos)
{
	struct tfs_entry *e = filp->private_data;
	return simple_read_from_buffer(buf, len, ppos, e->data, e->size);
}

static ssize_t tfs_file_write(struct file *filp, const char __user *buf, size_t len, loff_t *ppos)
{
	struct inode *inode = file_inode(filp);
	struct super_block *sb = inode->i_sb;
	struct tfs_sb_info *sbi = tfs_sbi(sb);
	struct tfs_entry *e = filp->private_data;
	size_t wlen;

	if (e->is_readonly)
		return -EPERM;
	if (*ppos != 0)
		return -EINVAL;
	if (len >= sizeof(e->data))
		return -EFBIG;

	wlen = len;
	if (copy_from_user(e->data, buf, wlen))
		return -EFAULT;
	e->data[wlen] = '\0';
	e->size = wlen;

	mutex_lock(&sbi->lock);
	tfs_update_state_locked(sb, e);
	mutex_unlock(&sbi->lock);

	inode->i_size = e->size;
	*ppos = wlen;
	inode_set_mtime_to_ts(inode, current_time(inode));
	inode_set_ctime_to_ts(inode, current_time(inode));
	return wlen;
}

static int tfs_file_open(struct inode *inode, struct file *filp)
{
	filp->private_data = inode->i_private;
	return 0;
}

static int tfs_setattr(struct mnt_idmap *idmap, struct dentry *dentry,
		       struct iattr *ia)
{
	struct inode *inode = d_inode(dentry);
	struct tfs_entry *e = inode->i_private;
	if (e && e->is_readonly)
		return -EPERM;

	if ((ia->ia_valid & ATTR_SIZE) && ia->ia_size == 0 && e && !e->is_readonly) {
		e->size = 0;
		e->data[0] = '\0';
		if (e->state_peer) {
			struct tfs_sb_info *sbi = tfs_sbi(inode->i_sb);
			mutex_lock(&sbi->lock);
			tfs_update_state_locked(inode->i_sb, e);
			mutex_unlock(&sbi->lock);
		}
	}
	return simple_setattr(idmap, dentry, ia);
}

static const struct inode_operations tfs_file_iops = {
	.setattr = tfs_setattr,
};

static const struct file_operations tfs_file_fops = {
	.owner = THIS_MODULE,
	.open = tfs_file_open,
	.read = tfs_file_read,
	.write = tfs_file_write,
	.llseek = generic_file_llseek,
};

static struct inode *tfs_get_inode(struct super_block *sb, umode_t mode,
				   struct tfs_entry *entry)
{
	struct inode *inode = new_inode(sb);
	if (!inode)
		return NULL;

	inode->i_ino = entry ? entry->ino : get_next_ino();
	inode_init_owner(&nop_mnt_idmap, inode, NULL, mode);
	inode_set_atime_to_ts(inode, current_time(inode));
	inode_set_mtime_to_ts(inode, current_time(inode));
	inode_set_ctime_to_ts(inode, current_time(inode));

	if (S_ISDIR(mode)) {
		inode->i_op = &simple_dir_inode_operations;
		inode->i_fop = &simple_dir_operations;
		inc_nlink(inode);
	} else {
		inode->i_op = &tfs_file_iops;
		inode->i_fop = &tfs_file_fops;
		inode->i_private = entry;
		if (entry)
			inode->i_size = entry->size;
	}
	return inode;
}

static struct dentry *tfs_lookup(struct inode *dir, struct dentry *dentry,
				 unsigned int flags)
{
	struct super_block *sb = dir->i_sb;
	struct tfs_sb_info *sbi = tfs_sbi(sb);
	struct tfs_entry *e;
	struct inode *inode = NULL;

	mutex_lock(&sbi->lock);
	e = tfs_find_entry_locked(sbi, dentry->d_name.name);
	if (e)
		inode = tfs_get_inode(sb, e->is_readonly ? 0444 : 0644, e);
	mutex_unlock(&sbi->lock);

	d_add(dentry, inode);
	return NULL;
}

static int tfs_create(struct mnt_idmap *idmap, struct inode *dir,
		      struct dentry *dentry, umode_t mode, bool excl)
{
	struct super_block *sb = dir->i_sb;
	struct tfs_sb_info *sbi = tfs_sbi(sb);
	struct tfs_entry *e;
	const struct transistor_model *m;
	struct inode *inode;

	m = tfs_validate_data_name(dentry->d_name.name);
	if (!m)
		return -EINVAL;

	mutex_lock(&sbi->lock);
	if (tfs_find_entry_locked(sbi, dentry->d_name.name)) {
		mutex_unlock(&sbi->lock);
		return -EEXIST;
	}
	e = tfs_alloc_entry_locked(sbi);
	if (!e) {
		mutex_unlock(&sbi->lock);
		return -ENOSPC;
	}
	strscpy(e->name, dentry->d_name.name, sizeof(e->name));
	e->is_readonly = false;
	e->is_state = false;
	e->model = m;
	e->size = 0;
	e->data[0] = '\0';
	mutex_unlock(&sbi->lock);

	inode = tfs_get_inode(sb, 0644, e);
	if (!inode)
		return -ENOMEM;
	d_instantiate(dentry, inode);
	return 0;
}

static int tfs_unlink(struct inode *dir, struct dentry *dentry)
{
	struct super_block *sb = dir->i_sb;
	struct tfs_sb_info *sbi = tfs_sbi(sb);
	struct tfs_entry *e;

	mutex_lock(&sbi->lock);
	e = tfs_find_entry_locked(sbi, dentry->d_name.name);
	if (!e) {
		mutex_unlock(&sbi->lock);
		return -ENOENT;
	}
	if (e->is_readonly || e->is_state) {
		mutex_unlock(&sbi->lock);
		return -EPERM;
	}
	if (e->state_peer) {
		tfs_drop_entry_locked(e->state_peer);
		e->state_peer = NULL;
	}
	tfs_drop_entry_locked(e);
	mutex_unlock(&sbi->lock);
	return simple_unlink(dir, dentry);
}

static const struct inode_operations tfs_dir_iops = {
	.lookup = tfs_lookup,
	.create = tfs_create,
	.unlink = tfs_unlink,
};

static int tfs_populate(struct super_block *sb)
{
	struct tfs_sb_info *sbi = tfs_sbi(sb);
	struct tfs_entry *readme;
	int rc;

	readme = tfs_alloc_entry_locked(sbi);
	if (!readme)
		return -ENOSPC;
	strscpy(readme->name, "README", sizeof(readme->name));
	readme->is_readonly = true;
	readme->size = strscpy(readme->data, tfs_readme, sizeof(readme->data));
	if ((ssize_t)readme->size < 0)
		readme->size = sizeof(readme->data) - 1;
	rc = tfs_publish_entry(sb, readme, 0444);
	if (rc) {
		tfs_drop_entry_locked(readme);
		return rc;
	}
	return 0;
}

static int tfs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct inode *root;
	struct tfs_sb_info *sbi;
	int rc;

	sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
	if (!sbi)
		return -ENOMEM;
	mutex_init(&sbi->lock);
	sbi->next_ino = 10;
	sb->s_magic = TFS_MAGIC;
	sb->s_blocksize = PAGE_SIZE;
	sb->s_blocksize_bits = PAGE_SHIFT;
	sb->s_fs_info = sbi;
	sb->s_time_gran = 1;

	root = tfs_get_inode(sb, S_IFDIR | 0755, NULL);
	if (!root) {
		rc = -ENOMEM;
		goto err;
	}
	root->i_op = &tfs_dir_iops;
	root->i_fop = &simple_dir_operations;

	sb->s_root = d_make_root(root);
	if (!sb->s_root) {
		rc = -ENOMEM;
		goto err;
	}

	mutex_lock(&sbi->lock);
	rc = tfs_populate(sb);
	mutex_unlock(&sbi->lock);
	if (rc)
		goto err_root;
	return 0;

err_root:
	dput(sb->s_root);
	sb->s_root = NULL;
err:
	kfree(sbi);
	sb->s_fs_info = NULL;
	return rc;
}

static int tfs_get_tree(struct fs_context *fc)
{
	return get_tree_nodev(fc, tfs_fill_super);
}

static void tfs_kill_sb(struct super_block *sb)
{
	kill_anon_super(sb);
	kfree(sb->s_fs_info);
	sb->s_fs_info = NULL;
}

static const struct fs_context_operations tfs_context_ops = {
	.get_tree = tfs_get_tree,
};

static int tfs_init_fs_context(struct fs_context *fc)
{
	fc->ops = &tfs_context_ops;
	return 0;
}

static struct file_system_type tfs_fs_type = {
	.owner = THIS_MODULE,
	.name = TFS_NAME,
	.init_fs_context = tfs_init_fs_context,
	.kill_sb = tfs_kill_sb,
	.fs_flags = FS_USERNS_MOUNT,
};

static int __init tfs_init(void)
{
	return register_filesystem(&tfs_fs_type);
}

static void __exit tfs_exit(void)
{
	unregister_filesystem(&tfs_fs_type);
}

module_init(tfs_init);
module_exit(tfs_exit);

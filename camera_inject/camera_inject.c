// SPDX-License-Identifier: GPL-2.0
/*
 * camera_inject - 相机帧注入(阶段5:dump 原始 buffer 摸像素格式)
 *
 * kprobe 挂 vb2_buffer_done,命中相机 capture buffer。
 *   inject=1 时 memset 覆写(验证注入);
 *   dump=1 时把一帧原始字节抓进 vmalloc,经 debugfs 导出到用户态分析格式。
 *
 * 参数(/sys/module/camera_inject/parameters/):
 *   inject     1=覆写 / 0=不覆写            (默认 0,阶段5默认不覆写只dump)
 *   fill       覆写填充字节                 (默认 0x80)
 *   max_bytes  只覆写 <= 此字节的 buffer,0=不限
 *   dump       1=抓一帧到 debugfs           (默认 0)
 *   target_len 只抓 length==此值的那路,0=第一个命中(默认 0)
 * debugfs:
 *   /sys/kernel/debug/caminj/frame  抓到的原始字节
 *   /sys/kernel/debug/caminj/info   抓到的 len/queue/格式提示
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linux/debugfs.h>
#include <linux/videodev2.h>
#include <media/videobuf2-core.h>

MODULE_LICENSE("GPL");
MODULE_AUTHOR("caminj");
MODULE_DESCRIPTION("camera frame inject - dump stage");

#define CAMINJ_MIN_PLANE (300 * 1024)

static int inject;
module_param(inject, int, 0644);
MODULE_PARM_DESC(inject, "1=overwrite hit buffers, 0=no overwrite");

static int fill = 0x80;
module_param(fill, int, 0644);
MODULE_PARM_DESC(fill, "fill byte for overwrite (0x80=neutral grey)");

static uint max_bytes;
module_param(max_bytes, uint, 0644);
MODULE_PARM_DESC(max_bytes, "only overwrite buffers <= this many bytes, 0=no limit");

static int dump;
module_param(dump, int, 0644);
MODULE_PARM_DESC(dump, "1=capture one frame to debugfs");

static uint target_len;
module_param(target_len, uint, 0644);
MODULE_PARM_DESC(target_len, "only dump buffer whose plane0 length == this, 0=first hit");

/* dump 缓冲:init 时预分配(原子上下文不能 vmalloc) */
#define CAMINJ_DUMP_CAP (8u * 1024 * 1024)   /* 抓至多 8MB,够覆盖预览各路 */
static void *dumpbuf;
static unsigned int dumped_len;
static unsigned long dumped_q;
static unsigned int dumped_buflen;
static int dumped;                            /* 1=已抓到,不再覆盖 */

static struct dentry *dbg_dir;

static int pre_vb2_done(struct kprobe *p, struct pt_regs *regs)
{
	struct vb2_buffer *vb = (struct vb2_buffer *)regs->regs[0];
	struct vb2_queue *q;
	unsigned int t, np, l0, n;
	void *va;

	if (!vb)
		return 0;
	np = vb->num_planes;
	if (np == 0 || np > VB2_MAX_PLANES)
		return 0;
	t = vb->type;
	if (t != V4L2_BUF_TYPE_VIDEO_CAPTURE &&
	    t != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
		return 0;
	l0 = vb->planes[0].length;
	if (l0 < CAMINJ_MIN_PLANE)
		return 0;

	q = vb->vb2_queue;
	va = vb2_plane_vaddr(vb, 0);

	/* 抓一帧:不睡眠,memcpy 到预分配 buffer */
	if (dump && !READ_ONCE(dumped) && va && dumpbuf &&
	    (target_len == 0 || l0 == target_len)) {
		n = min(l0, CAMINJ_DUMP_CAP);
		memcpy(dumpbuf, va, n);
		dumped_len = n;
		dumped_buflen = l0;
		dumped_q = (unsigned long)q;
		smp_wmb();
		WRITE_ONCE(dumped, 1);
		pr_info("[caminj] DUMPED q=%px len=%u (cap %u) used=%u\n",
			q, l0, n, vb->planes[0].bytesused);
	}

	if (inject && va && (max_bytes == 0 || l0 <= max_bytes)) {
		memset(va, fill, l0);
		printk_ratelimited(KERN_INFO
			"[caminj] WROTE q=%px type=%u len=%u fill=0x%02x\n",
			q, t, l0, fill & 0xff);
	} else {
		printk_ratelimited(KERN_INFO
			"[caminj] seen  q=%px type=%u planes=%u len=%u used=%u vaddr=%px\n",
			q, t, np, l0, vb->planes[0].bytesused, va);
	}
	return 0;
}

static ssize_t frame_read(struct file *f, char __user *ubuf, size_t cnt, loff_t *ppos)
{
	if (!READ_ONCE(dumped))
		return 0;
	return simple_read_from_buffer(ubuf, cnt, ppos, dumpbuf, dumped_len);
}
static const struct file_operations frame_fops = { .read = frame_read };

static ssize_t info_read(struct file *f, char __user *ubuf, size_t cnt, loff_t *ppos)
{
	char b[160];
	int n;

	if (!READ_ONCE(dumped))
		n = scnprintf(b, sizeof(b), "dumped=0 (open camera first)\n");
	else
		n = scnprintf(b, sizeof(b),
			"dumped=1 q=0x%lx plane0_len=%u captured=%u\n",
			dumped_q, dumped_buflen, dumped_len);
	return simple_read_from_buffer(ubuf, cnt, ppos, b, n);
}
static const struct file_operations info_fops = { .read = info_read };

static struct kprobe kp = {
	.symbol_name = "vb2_buffer_done",
	.pre_handler = pre_vb2_done,
};

static int __init caminj_init(void)
{
	int ret;

	dumpbuf = vmalloc(CAMINJ_DUMP_CAP);
	if (dumpbuf) {
		dbg_dir = debugfs_create_dir("caminj", NULL);
		debugfs_create_file("frame", 0400, dbg_dir, NULL, &frame_fops);
		debugfs_create_file("info", 0400, dbg_dir, NULL, &info_fops);
	}

	ret = register_kprobe(&kp);
	pr_info("[caminj] init: register_kprobe=%d addr=%px inject=%d dump=%d dumpbuf=%px\n",
		ret, kp.addr, inject, dump, dumpbuf);
	if (ret) {
		debugfs_remove_recursive(dbg_dir);
		vfree(dumpbuf);
		dumpbuf = NULL;
	}
	return ret;
}

static void __exit caminj_exit(void)
{
	unregister_kprobe(&kp);
	debugfs_remove_recursive(dbg_dir);
	vfree(dumpbuf);
	pr_info("[caminj] exit\n");
}

module_init(caminj_init);
module_exit(caminj_exit);

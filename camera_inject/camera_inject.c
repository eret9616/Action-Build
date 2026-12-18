// SPDX-License-Identifier: GPL-2.0
/*
 * camera_inject - 相机帧注入(阶段5:贴任意静态图)
 *
 * kprobe 挂 vb2_buffer_done,命中相机 capture buffer。三种模式:
 *   dump=1            抓一帧原始字节到 debugfs/frame(摸格式用)
 *   inject=1 + 已推帧  memcpy 用户态经 debugfs/inject_frame 推来的图(贴图)
 *   inject=1 + 未推帧  memset(fill)(纯色验证)
 *
 * 参数(/sys/module/camera_inject/parameters/):
 *   inject 1=覆写 0=不覆写  fill 纯色字节  max_bytes 覆写上限
 *   dump 1=抓帧  target_len 只作用于 plane0 length==此值的那路,0=第一个命中
 * debugfs(/sys/kernel/debug/caminj/):
 *   frame         读:dump 到的原始字节
 *   info          读:dump/inject 状态
 *   inject_frame  写:把一帧(按目标 stride/NV12 预转好)推进来,供 inject 贴
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linux/debugfs.h>
#include <linux/uaccess.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/videodev2.h>
#include <media/videobuf2-core.h>

MODULE_LICENSE("GPL");
MODULE_AUTHOR("caminj");
MODULE_DESCRIPTION("camera frame inject - still image stage");

#define CAMINJ_MIN_PLANE (300 * 1024)
#define CAMINJ_CAP (8u * 1024 * 1024)

static int inject;
module_param(inject, int, 0644);
static int fill = 0x80;
module_param(fill, int, 0644);
static uint max_bytes;
module_param(max_bytes, uint, 0644);
static int dump;
module_param(dump, int, 0644);
static uint target_len;
module_param(target_len, uint, 0644);

static void *dumpbuf;                 /* dump 抓帧 */
static unsigned int dumped_len, dumped_buflen;
static unsigned long dumped_q;
static int dumped;

static void *injbuf;                  /* 用户态推来的注入帧 */
static unsigned int inj_len;

static struct dentry *dbg_dir;

/* 把 CPU memcpy 写进 buffer 的数据刷回内存,供显示端(走 DMA 读内存)看到,
 * 否则脏缓存行残留会和旧帧混出规律横纹。dma-contig 的 cookie 即 dma 地址。 */
static void caminj_sync_to_dev(struct vb2_buffer *vb, struct vb2_queue *q,
			       unsigned int len)
{
	void *ck;

	if (!q || !q->dev)
		return;
	ck = vb2_plane_cookie(vb, 0);
	if (!ck)
		return;
	dma_sync_single_for_device(q->dev, *(dma_addr_t *)ck, len, DMA_TO_DEVICE);
}

static int pre_vb2_done(struct kprobe *p, struct pt_regs *regs)
{
	struct vb2_buffer *vb = (struct vb2_buffer *)regs->regs[0];
	struct vb2_queue *q;
	unsigned int t, np, l0, n;
	bool do_dump, do_inject;
	void *va;

	if (!vb)
		return 0;
	np = vb->num_planes;
	/* 诊断:打印每个经过的 buffer 的类型/平面数/首平面长度/是否中断上下文,
	 * 用来找实时预览里是否存在可注入的 raw 输入(OUTPUT 类型)缓冲。 */
	printk_ratelimited(KERN_INFO "[caminj] bd t=%u np=%u l0=%u irq=%d\n",
		vb->type, np,
		(np && np <= VB2_MAX_PLANES) ? vb->planes[0].length : 0u,
		(int)!!in_interrupt());
	/* vb2_plane_vaddr 可能触发 dma_buf_vmap→vmalloc(会睡眠)。抓拍完成帧走
	 * 硬件中断(atomic/IRQ)上下文,此时 vmap 会 BUG→内核 panic 重启。
	 * 预览帧走可睡眠线程所以正常,一抓拍就崩。中断上下文一律跳过。 */
	if (in_interrupt())
		return 0;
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

	/* 先判定这帧是否要处理。只有目标那一路才 vmap;非目标(如 20MB 抓拍
	 * buffer)直接返回,不做昂贵且可能触发睡眠的映射。 */
	do_dump = (dump && !READ_ONCE(dumped) && dumpbuf &&
		   (target_len == 0 || l0 == target_len));
	do_inject = (inject && (max_bytes == 0 || l0 <= max_bytes) &&
		     (target_len == 0 || l0 == target_len));
	if (!do_dump && !do_inject) {
		if (!dump)
			printk_ratelimited(KERN_INFO
				"[caminj] seen  q=%px type=%u len=%u used=%u\n",
				q, t, l0, vb->planes[0].bytesused);
		return 0;
	}

	va = vb2_plane_vaddr(vb, 0);
	if (!va)
		return 0;

	if (do_dump) {
		n = min(l0, CAMINJ_CAP);
		memcpy(dumpbuf, va, n);
		dumped_len = n; dumped_buflen = l0; dumped_q = (unsigned long)q;
		smp_wmb(); WRITE_ONCE(dumped, 1);
		pr_info("[caminj] DUMPED q=%px len=%u cap=%u\n", q, l0, n);
	}

	if (do_inject) {
		unsigned int il = READ_ONCE(inj_len);

		if (il && injbuf) {
			/* 贴图:推来的帧按目标 buffer 大小对齐覆写 */
			n = min(l0, il);
			memcpy(va, injbuf, n);
			caminj_sync_to_dev(vb, q, n);
			printk_ratelimited(KERN_INFO
				"[caminj] PASTE q=%px len=%u from=%u\n", q, l0, n);
		} else {
			memset(va, fill, l0);
			caminj_sync_to_dev(vb, q, l0);
			printk_ratelimited(KERN_INFO
				"[caminj] FILL  q=%px len=%u fill=0x%02x\n",
				q, l0, fill & 0xff);
		}
	}
	return 0;
}


static ssize_t frame_read(struct file *f, char __user *u, size_t c, loff_t *p)
{
	if (!READ_ONCE(dumped))
		return 0;
	return simple_read_from_buffer(u, c, p, dumpbuf, dumped_len);
}
static const struct file_operations frame_fops = { .read = frame_read };

static ssize_t info_read(struct file *f, char __user *u, size_t c, loff_t *p)
{
	char b[200];
	int n = scnprintf(b, sizeof(b),
		"dumped=%d q=0x%lx plane0_len=%u captured=%u | inj_len=%u\n",
		READ_ONCE(dumped), dumped_q, dumped_buflen, dumped_len,
		READ_ONCE(inj_len));
	return simple_read_from_buffer(u, c, p, b, n);
}
static const struct file_operations info_fops = { .read = info_read };

/* 用户态推注入帧:cat img.nv12 > inject_frame */
static ssize_t inj_write(struct file *f, const char __user *u, size_t c, loff_t *p)
{
	loff_t pos = *p;

	if (!injbuf)
		return -ENOMEM;
	if (pos == 0)
		WRITE_ONCE(inj_len, 0);          /* 新一轮写入,先清长度 */
	if (pos + c > CAMINJ_CAP)
		c = (pos < CAMINJ_CAP) ? (CAMINJ_CAP - pos) : 0;
	if (c && copy_from_user((char *)injbuf + pos, u, c))
		return -EFAULT;
	*p = pos + c;
	if (pos + c > READ_ONCE(inj_len)) {
		smp_wmb();
		WRITE_ONCE(inj_len, pos + c);
	}
	return c;
}
static const struct file_operations inj_fops = { .write = inj_write };

static struct kprobe kp = {
	.symbol_name = "vb2_buffer_done",
	.pre_handler = pre_vb2_done,
};

static int __init caminj_init(void)
{
	int ret;

	dumpbuf = vmalloc(CAMINJ_CAP);
	injbuf = vmalloc(CAMINJ_CAP);
	if (dumpbuf && injbuf) {
		dbg_dir = debugfs_create_dir("caminj", NULL);
		debugfs_create_file("frame", 0400, dbg_dir, NULL, &frame_fops);
		debugfs_create_file("info", 0400, dbg_dir, NULL, &info_fops);
		debugfs_create_file("inject_frame", 0200, dbg_dir, NULL, &inj_fops);
	}
	ret = register_kprobe(&kp);
	pr_info("[caminj] init: reg=%d addr=%px inject=%d dump=%d buf=%px/%px\n",
		ret, kp.addr, inject, dump, dumpbuf, injbuf);
	if (ret) {
		debugfs_remove_recursive(dbg_dir);
		vfree(dumpbuf); vfree(injbuf);
		dumpbuf = injbuf = NULL;
	}
	return ret;
}

static void __exit caminj_exit(void)
{
	unregister_kprobe(&kp);
	debugfs_remove_recursive(dbg_dir);
	vfree(dumpbuf); vfree(injbuf);
	pr_info("[caminj] exit\n");
}

module_init(caminj_init);
module_exit(caminj_exit);

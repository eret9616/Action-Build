// SPDX-License-Identifier: GPL-2.0
/*
 * camera_inject - 相机帧注入(第二阶段:覆写验证)
 *
 * kprobe 挂 vb2_buffer_done(GKI 导出,ISP 填完一帧还给 userspace 的必经点)。
 * 命中"像相机帧"的 vb2_buffer 后,用 vb2_plane_vaddr 拿内核线性地址,
 * 直接 memset 覆写 —— 验证内核层注入生效(取景框应变成 fill 指定的纯色)。
 *
 * 可调参数(/sys/module/camera_inject/parameters/):
 *   inject    1=覆写,0=只侦察打印          (默认 1)
 *   fill      覆写填充字节,0x80=中性灰      (默认 0x80)
 *   max_bytes 只覆写 <= 此字节的 buffer,0=不限(默认 0)
 *             —— 想跳过 20MB 全尺寸大 buffer、只动小预览流时设此值
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/videodev2.h>
#include <media/videobuf2-core.h>

MODULE_LICENSE("GPL");
MODULE_AUTHOR("caminj");
MODULE_DESCRIPTION("camera frame inject - overwrite stage");

/* 只关注大于此阈值的 capture 平面,滤掉 metadata/统计等小 buffer */
#define CAMINJ_MIN_PLANE (300 * 1024)

static int inject = 1;
module_param(inject, int, 0644);
MODULE_PARM_DESC(inject, "1=overwrite hit buffers, 0=probe-only");

static int fill = 0x80;
module_param(fill, int, 0644);
MODULE_PARM_DESC(fill, "fill byte for overwrite (0x80=neutral grey)");

static uint max_bytes;
module_param(max_bytes, uint, 0644);
MODULE_PARM_DESC(max_bytes, "only overwrite buffers <= this many bytes, 0=no limit");

static int pre_vb2_done(struct kprobe *p, struct pt_regs *regs)
{
	struct vb2_buffer *vb = (struct vb2_buffer *)regs->regs[0];
	struct vb2_queue *q;
	unsigned int t, np, l0;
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

	if (inject && va && (max_bytes == 0 || l0 <= max_bytes)) {
		/* buffer 已填满、即将交 userspace,此刻覆写覆盖真实画面 */
		memset(va, fill, l0);
		printk_ratelimited(KERN_INFO
			"[caminj] WROTE q=%px type=%u len=%u fill=0x%02x vaddr=%px\n",
			q, t, l0, fill & 0xff, va);
	} else {
		printk_ratelimited(KERN_INFO
			"[caminj] seen  q=%px type=%u planes=%u len=%u used=%u dbuf=%px vaddr=%px\n",
			q, t, np, l0, vb->planes[0].bytesused,
			vb->planes[0].dbuf, va);
	}
	return 0;
}

static struct kprobe kp = {
	.symbol_name = "vb2_buffer_done",
	.pre_handler = pre_vb2_done,
};

static int __init caminj_init(void)
{
	int ret = register_kprobe(&kp);

	pr_info("[caminj] init: register_kprobe(vb2_buffer_done)=%d addr=%px inject=%d fill=0x%02x\n",
		ret, kp.addr, inject, fill & 0xff);
	return ret;
}

static void __exit caminj_exit(void)
{
	unregister_kprobe(&kp);
	pr_info("[caminj] exit\n");
}

module_init(caminj_init);
module_exit(caminj_exit);

// SPDX-License-Identifier: GPL-2.0
/*
 * camera_inject - 相机帧注入(第一阶段:侦察,只读不改)
 *
 * kprobe 挂 vb2_buffer_done(GKI 导出,ISP 填完一帧还给 userspace 的必经点),
 * 打印每个"像相机帧"的 vb2_buffer 特征,为下一版 dma_buf_vmap 覆写定位目标。
 * 只读结构字段 + 限频打印,不触碰 buffer 内容。
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/printk.h>
#include <linux/videodev2.h>
#include <media/videobuf2-core.h>

MODULE_LICENSE("GPL");
MODULE_AUTHOR("caminj");
MODULE_DESCRIPTION("camera frame inject - probe stage");

/* 只关注大于此阈值的 capture 平面,滤掉 metadata/统计等小 buffer */
#define CAMINJ_MIN_PLANE (300 * 1024)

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
	printk_ratelimited(KERN_INFO
		"[caminj] vb=%px q=%px type=%u planes=%u p0.len=%u used=%u dbuf=%px vaddr=%px\n",
		vb, q, t, np, l0, vb->planes[0].bytesused,
		vb->planes[0].dbuf, va);
	return 0;
}

static struct kprobe kp = {
	.symbol_name = "vb2_buffer_done",
	.pre_handler = pre_vb2_done,
};

static int __init caminj_init(void)
{
	int ret = register_kprobe(&kp);

	pr_info("[caminj] init: register_kprobe(vb2_buffer_done)=%d addr=%px\n",
		ret, kp.addr);
	return ret;
}

static void __exit caminj_exit(void)
{
	unregister_kprobe(&kp);
	pr_info("[caminj] exit\n");
}

module_init(caminj_init);
module_exit(caminj_exit);

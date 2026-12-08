// SPDX-License-Identifier: GPL-2.0
/*
 * camera_inject - 相机帧注入
 *
 * kprobe 挂 vb2_buffer_done(GKI 导出,ISP 填完一帧还给 userspace 的必经点)。
 * 阶段4:在该点用 vb2_plane_vaddr 拿到的内核 vaddr 直接 memset 覆写像素,
 *        验证取景框/拍照可见变化(内核态可写,绕过 cameraserver 层 ENODEV 死路)。
 *
 * 模块参数(insmod camera_inject.ko key=val):
 *   probe_only=1  只打印不覆写(退回侦察版行为),默认 0
 *   fill=0x80     覆写填充字节,默认 0x80(Y=UV=128→纯灰),0xFF 更亮
 *   min_kb=300    只处理 planes[0].bytesused 下限(KB),默认 300
 *   max_kb=8192   上限(KB),默认 8192,排除 ~20MB 全尺寸拍照流(原子上下文覆写太慢)
 *   y_only=0      =1 只覆写前 2/3(约 YUV420 的 Y 平面),保留色度→画面变暗但不纯灰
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
MODULE_DESCRIPTION("camera frame inject");

static int probe_only;
static int fill = 0x80;
static int min_kb = 300;
static int max_kb = 8192;
static int y_only;
module_param(probe_only, int, 0644);
module_param(fill, int, 0644);
module_param(min_kb, int, 0644);
module_param(max_kb, int, 0644);
module_param(y_only, int, 0644);

static unsigned long hit_count;

static int pre_vb2_done(struct kprobe *p, struct pt_regs *regs)
{
	struct vb2_buffer *vb = (struct vb2_buffer *)regs->regs[0];
	unsigned int t, np, used;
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
	used = vb->planes[0].bytesused;
	if (!used)
		used = vb->planes[0].length;
	if (used < (unsigned int)min_kb * 1024 ||
	    used > (unsigned int)max_kb * 1024)
		return 0;

	va = vb2_plane_vaddr(vb, 0);
	if (!va)
		return 0;

	if (probe_only) {
		printk_ratelimited(KERN_INFO
			"[caminj] probe vb=%px type=%u planes=%u used=%u vaddr=%px\n",
			vb, t, np, used, va);
		return 0;
	}

	/* 覆写:y_only 只填前 2/3(≈Y 平面),否则整帧 */
	if (y_only)
		memset(va, fill, used * 2 / 3);
	else
		memset(va, fill, used);

	if ((hit_count++ % 120) == 0)
		printk_ratelimited(KERN_INFO
			"[caminj] inject used=%u fill=0x%02x y_only=%d (#%lu)\n",
			used, fill & 0xff, y_only, hit_count);
	return 0;
}

static struct kprobe kp = {
	.symbol_name = "vb2_buffer_done",
	.pre_handler = pre_vb2_done,
};

static int __init caminj_init(void)
{
	int ret = register_kprobe(&kp);

	pr_info("[caminj] init: kprobe(vb2_buffer_done)=%d addr=%px probe_only=%d fill=0x%02x min_kb=%d max_kb=%d y_only=%d\n",
		ret, kp.addr, probe_only, fill & 0xff, min_kb, max_kb, y_only);
	return ret;
}

static void __exit caminj_exit(void)
{
	unregister_kprobe(&kp);
	pr_info("[caminj] exit (hits=%lu)\n", hit_count);
}

module_init(caminj_init);
module_exit(caminj_exit);

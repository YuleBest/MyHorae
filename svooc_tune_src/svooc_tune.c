// SPDX-License-Identifier: GPL-2.0
/*
 * svooc_tune —— 跨机型通用 SVOOC 拟合壳温探进式阶梯内核模块
 *
 * 设计目标：
 *   1. 零硬编码偏移：以全局符号 cgcl_strategy_register 为锚点，自动解码
 *      cgcl_strategy_desc、定位 cgcl_strategy_get_data 及结构体字段偏移；
 *   2. 零硬编码功率/档位：首次运行时遍历当前设备生效的 cgcl 策略表，
 *      动态提取 [min_level, max_level] 与原厂最高温控红线作为安全边界；
 *   3. 纯内核探进式阶梯：运行时 0 用户态后台进程，跟随原厂调度节拍，
 *      根据拟合壳温（shell_temp）与温升斜率动态试探升降档；
 *   4. 用户态配置 + 热加载：开机一次性读取配置写入 sysfs 参数即退出，
 *      修改配置后写 reload=1 原子热更新并复位状态机；
 *   5. 不改 FV_MAX 截止电压，不碰老化策略，停用/卸载零残留。
 */
#include <linux/atomic.h>
#include <linux/irqflags.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/thermal.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/workqueue.h>

#define KADDR_MIN 0xffff000000000000UL
#define KADDR_MAX ((unsigned long)-4095UL)
#define CGCL_ROW_SZ   0x14
#define CGCL_MAX_ROWS 16
#define MAX_CFG_STEPS 8
#define MAX_CURVE_PTS 24
#define VOOCPHY_CV_GUARD_MV 4380

static inline bool kaddr_valid(unsigned long p)
{
	return p >= KADDR_MIN && p < KADDR_MAX;
}

static int rd_mem(void *dst, const void *src, size_t n)
{
	if (!src || !kaddr_valid((unsigned long)src))
		return -EFAULT;
	return copy_from_kernel_nofault(dst, src, n);
}

static bool rd_u32_checked(unsigned long a, u32 *out)
{
	u32 v = 0;

	if (rd_mem(&v, (const void *)a, sizeof(v)) != 0)
		return false;
	*out = v;
	return true;
}

static bool rd_u64_checked(unsigned long a, unsigned long *out)
{
	unsigned long v = 0;

	if (rd_mem(&v, (const void *)a, sizeof(v)) != 0)
		return false;
	*out = v;
	return true;
}

static u32 rd_u32(unsigned long a)
{
	u32 v = 0;

	rd_mem(&v, (const void *)a, 4);
	return v;
}

static int rd_str(char *dst, const void *src, size_t n)
{
	size_t i;

	if (!dst || !n || !src || !kaddr_valid((unsigned long)src))
		return -EFAULT;
	for (i = 0; i < n - 1; i++) {
		char c = 0;

		if (copy_from_kernel_nofault(&c, (const char *)src + i, 1) != 0) {
			dst[0] = '\0';
			return -EFAULT;
		}
		dst[i] = c;
		if (c == '\0')
			return 0;
	}
	dst[n - 1] = '\0';
	return 0;
}

static int int_str(char *buf, int v)
{
	char rev[12];
	unsigned int u;
	int n = 0, r = 0, i;

	if (v < 0) {
		buf[n++] = '-';
		u = 0U - (unsigned int)v;
	} else {
		u = (unsigned int)v;
	}
	if (u == 0U) {
		buf[n++] = '0';
		return n;
	}
	while (u > 0U) {
		rev[r++] = '0' + (u % 10U);
		u /= 10U;
	}
	for (i = r - 1; i >= 0; i--)
		buf[n++] = rev[i];
	return n;
}

/* ============================================================================
 * 内核原生自旋锁（同时禁止抢占与本地中断，避免 PREEMPT 竞争卡死 CPU）
 * ==========================================================================*/
static DEFINE_RAW_SPINLOCK(tune_lock_obj);

static inline void tune_lock(unsigned long *flags)
{
	raw_spin_lock_irqsave(&tune_lock_obj, *flags);
}

static inline void tune_unlock(unsigned long flags)
{
	raw_spin_unlock_irqrestore(&tune_lock_obj, flags);
}

/* ============================================================================
 * 动态解析 cgcl_strategy_get_data 与结构体偏移
 * ==========================================================================*/
struct cgcl_bounds {
	bool ready;
	int num_rows;
	int min_level;
	int max_level;
	int safe_temp_max;
};

struct strat_desc {
	unsigned long gd_addr;
	int rows_off;
	int cur_lvl_off;
	int last_temp_off;
	struct cgcl_bounds bounds;
};

static struct strat_desc g_cgcl = { .rows_off = -1, .cur_lvl_off = -1, .last_temp_off = -1 };
static struct strat_desc g_puc = { .rows_off = -1, .cur_lvl_off = -1, .last_temp_off = -1 };
static bool kp_ok;
static bool puc_kp_ok;

static bool a64_entry_ok(u32 insn)
{
	switch (insn) {
	case 0xD503233F: /* paciasp */
	case 0xD503237F: /* pacibsp */
	case 0xD503245F: /* bti c */
	case 0xD503249F: /* bti j */
	case 0xD50324DF: /* bti jc */
	case 0x910003FD: /* mov x29, sp */
		return true;
	default:
		break;
	}
	if ((insn & 0xFFC07FFFu) == 0xA9807BFDu) /* stp x29, x30, [sp, #-N]! */
		return true;
	if ((insn & 0xFF8003FFu) == 0xD10003FFu) /* sub sp, sp, #N */
		return true;
	return false;
}

static unsigned long decode_adrp_add(unsigned long pc, u32 adrp, u32 add)
{
	long immhi = (long)((adrp >> 5) & 0x7FFFFu);
	long immlo = (long)((adrp >> 29) & 0x3u);
	long imm = (immhi << 2) | immlo;

	if (imm & (1L << 20))
		imm -= (1L << 21);
	imm <<= 12;
	return (pc & ~0xFFFUL) + (unsigned long)imm + (unsigned long)((add >> 10) & 0xFFFu);
}

static unsigned long find_strategy_desc(unsigned long reg_fn)
{
	u32 w[12];
	int i;

	for (i = 0; i < 12; i++)
		w[i] = rd_u32(reg_fn + (unsigned long)i * 4);
	for (i = 0; i + 1 < 12; i++) {
		if ((w[i] & 0x9F000000u) != 0x90000000u)
			continue;
		if ((w[i + 1] & 0xFFC00000u) != 0x91000000u)
			continue;
		if ((w[i] & 0x1Fu) != (w[i + 1] & 0x1Fu))
			continue;
		if ((w[i] & 0x1Fu) != ((w[i + 1] >> 5) & 0x1Fu))
			continue;
		return decode_adrp_add(reg_fn + (unsigned long)i * 4, w[i], w[i + 1]);
	}
	return 0;
}

/* 校验函数体是否符合 strategy_get_data 指纹，并提取关键偏移 */
static bool scan_strategy_get_data(unsigned long fn, struct strat_desc *sd, bool *uses_x1_out)
{
	u32 w[160];
	u32 base_mask = 1u << 0; /* x0 = strategy struct */
	int i;
	bool has_stride = false, uses_x1 = false;
	int rows_off = -1, lvl_off = -1, temp_off = -1;

	if (!a64_entry_ok(rd_u32(fn)))
		return false;

	for (i = 0; i < 160; i++)
		w[i] = rd_u32(fn + (unsigned long)i * 4);

	for (i = 0; i < 160; i++) {
		if (i < 32 &&
		    ((w[i] & 0xFFFFFFE0u) == 0xAA0103E0u || /* mov xN, x1 */
		     (w[i] & 0xFE00001Fu) == 0xB4000001u || /* cbz/cbnz x1, ... */
		     w[i] == 0xF100003Fu))                  /* cmp x1, #0 */
			uses_x1 = true;

		if ((w[i] & 0xFFE0FFE0u) == 0xAA0003E0u) {
			u32 rm = (w[i] >> 16) & 0x1Fu;
			u32 rd = w[i] & 0x1Fu;

			if (rd < 31 && rm < 31 && (base_mask & (1u << rm)))
				base_mask |= (1u << rd);
		}
		if ((w[i] & 0xFF800000u) == 0x52800000u &&
		    ((w[i] >> 5) & 0xFFFFu) == CGCL_ROW_SZ) {
			has_stride = true;
		}
		if (rows_off < 0 && (w[i] & 0xFFC00000u) == 0xF9400000u) {
			u32 rn = (w[i] >> 5) & 0x1Fu;
			int off = (int)(((w[i] >> 10) & 0xFFFu) * 8);

			if ((base_mask & (1u << rn)) && off >= 0x08 && off <= 0x30)
				rows_off = off;
		}
		if ((w[i] & 0xFFC00000u) == 0xB9400000u) {
			u32 rn = (w[i] >> 5) & 0x1Fu;
			int off = (int)(((w[i] >> 10) & 0xFFFu) * 4);

			if ((base_mask & (1u << rn)) && off >= 0x20 && off <= 0x48) {
				if (temp_off < 0)
					temp_off = off;
				else if (lvl_off < 0 && off != temp_off)
					lvl_off = off;
			}
		}
	}

	if (!has_stride || rows_off < 0 || temp_off < 0 || lvl_off < 0)
		return false;

	sd->rows_off = rows_off;
	sd->last_temp_off = temp_off;
	sd->cur_lvl_off = lvl_off;
	if (uses_x1_out)
		*uses_x1_out = uses_x1;
	return true;
}

static bool scan_puc_get_data(unsigned long fn, bool *uses_x1_out)
{
	u32 w[160];
	int i;
	bool has_stride = false, has_tbl = false, uses_x1 = false;

	if (!rd_u32_checked(fn, &w[0]) || !a64_entry_ok(w[0]))
		return false;

	for (i = 1; i < 160; i++) {
		if (!rd_u32_checked(fn + (unsigned long)i * 4, &w[i]))
			return false;
	}

	for (i = 0; i < 160; i++) {
		if (i < 32 &&
		    ((w[i] & 0xFFFFFFE0u) == 0xAA0103E0u || /* mov xN, x1 */
		     (w[i] & 0xFE00001Fu) == 0xB4000001u || /* cbz/cbnz x1, ... */
		     w[i] == 0xF100003Fu))                  /* cmp x1, #0 */
			uses_x1 = true;

		if ((w[i] & 0xFF800000u) == 0x52800000u &&
		    ((w[i] >> 5) & 0xFFFFu) == CGCL_ROW_SZ) {
			has_stride = true;
		}
		if ((w[i] & 0xFFC00000u) == 0xF9400000u) {
			int off = (int)(((w[i] >> 10) & 0xFFFu) * 8);

			if (off >= 0x200 && off <= 0x450)
				has_tbl = true;
		}
	}
	if (uses_x1_out)
		*uses_x1_out = uses_x1;
	return has_stride && has_tbl;
}

static unsigned long lookup_sym_addr(const char * const *cands, int n)
{
	int i;

	for (i = 0; i < n; i++) {
		struct kprobe kp = { .symbol_name = cands[i] };

		if (register_kprobe(&kp) == 0) {
			unsigned long addr = (unsigned long)kp.addr;

			unregister_kprobe(&kp);
			if (kaddr_valid(addr) && !(addr & 3))
				return addr;
		}
	}
	return 0;
}

static int resolve_strategy_get_data(const char *anchor_sym, const char * const *direct_syms,
				     int n_direct, struct strat_desc *sd, bool is_puc)
{
	struct kprobe anchor = { .symbol_name = anchor_sym };
	unsigned long reg_fn, desc;
	unsigned long best_cand = 0;
	int best_off = -1;
	struct strat_desc best_sd = *sd;
	int off;

	/* 优先按真实符号名直连，零反汇编误差（跨 5.15/6.1/6.6/6.12 通用） */
	if (direct_syms && n_direct > 0) {
		unsigned long direct = lookup_sym_addr(direct_syms, n_direct);

		if (direct) {
			struct strat_desc tmp = *sd;
			bool x1 = false;

			if ((is_puc ? scan_puc_get_data(direct, &x1)
				    : scan_strategy_get_data(direct, &tmp, &x1)) && x1) {
				*sd = tmp;
				sd->gd_addr = direct;
				pr_info("svooc_tune: %s direct get_data=%px (rows=%#x t=%#x lvl=%#x x1=1)\n",
					anchor_sym, (void *)direct,
					sd->rows_off, sd->last_temp_off, sd->cur_lvl_off);
				return 0;
			}
		}
	}

	/* 无符号机型兜底：严格要求双参数 x1 校验通过，否则拒绝注册（fail-closed） */
	if (register_kprobe(&anchor))
		return -ENOENT;
	reg_fn = (unsigned long)anchor.addr;
	unregister_kprobe(&anchor);

	if (!kaddr_valid(reg_fn) || (reg_fn & 3))
		return -EINVAL;

	desc = find_strategy_desc(reg_fn);
	if (!kaddr_valid(desc) || (desc & 7))
		return -EINVAL;

	for (off = 0x10; off <= 0x70; off += 8) {
		unsigned long cand = 0;
		struct strat_desc tmp = *sd;
		bool x1 = false;

		if (!rd_u64_checked(desc + (unsigned long)off, &cand) ||
		    !kaddr_valid(cand) || (cand & 3))
			continue;
		if (is_puc) {
			if (scan_puc_get_data(cand, &x1) && x1) {
				best_cand = cand;
				best_off = off;
			}
		} else if (scan_strategy_get_data(cand, &tmp, &x1) && x1) {
			best_cand = cand;
			best_off = off;
			best_sd = tmp;
		}
	}

	if (best_cand) {
		*sd = best_sd;
		sd->gd_addr = best_cand;
		pr_info("svooc_tune: %s get_data=%px (desc+%#x rows=%#x t=%#x lvl=%#x x1=1)\n",
			anchor_sym, (void *)best_cand, best_off,
			sd->rows_off, sd->last_temp_off, sd->cur_lvl_off);
		return 0;
	}
	return -ENOENT;
}

/* ============================================================================
 * 动态解析 oplus_voocphy_set_fastchg_current 结构体偏移（零硬编码，fail-closed）
 * ==========================================================================*/
struct voocphy_desc {
	unsigned long fn_addr;
	int off_max;
	int off_ap;
	int off_full;
	int off_temp;
	int off_spec;
	int off_expect;
};

static struct voocphy_desc g_voocphy = {
	.off_max = -1, .off_ap = -1, .off_full = -1,
	.off_temp = -1, .off_spec = -1, .off_expect = -1,
};
static bool voocphy_kp_ok;
static atomic_t g_vp_canary = ATOMIC_INIT(0); /* 0=pending, 1=ok, -1=tripped */

#define VP_SCAN_MAX_INSNS 320
#define VP_OSET_MAX       10

struct vp_oset {
	int n;
	int offs[VP_OSET_MAX];
};

struct vp_scan_ws {
	u32 w[VP_SCAN_MAX_INSNS];
	unsigned long adrp_pc[31];
	u32 adrp_insn[31];
	unsigned long str_addr[31];
	int ldr_off[31];
	struct vp_oset srcs[31];
	char fmt_buf[160];
};

static bool vp_off_ok(int off)
{
	return off >= 0x40 && off <= 0x1000 && (off & 3) == 0;
}

static void vp_oset_add(struct vp_oset *s, int off)
{
	int i;

	for (i = 0; i < s->n; i++)
		if (s->offs[i] == off)
			return;
	if (s->n < VP_OSET_MAX)
		s->offs[s->n++] = off;
}

static void vp_oset_merge(struct vp_oset *dst, const struct vp_oset *a, const struct vp_oset *b)
{
	struct vp_oset tmp;
	int i;

	tmp.n = 0;
	for (i = 0; i < a->n; i++)
		vp_oset_add(&tmp, a->offs[i]);
	for (i = 0; i < b->n; i++)
		vp_oset_add(&tmp, b->offs[i]);
	*dst = tmp;
}

static bool vp_oset_has(const struct vp_oset *s, int off)
{
	int i;

	for (i = 0; i < s->n; i++)
		if (s->offs[i] == off)
			return true;
	return false;
}

static int vp_fmt_arg_reg(const char *fmt, const char *key)
{
	const char *p = strstr(fmt, key);
	const char *q;
	int spec_idx = 0;

	if (!p)
		return -1;
	for (q = fmt; q < p; q++) {
		if (*q == '%') {
			if (q + 1 < p && q[1] == '%')
				q++;
			else
				spec_idx++;
		}
	}
	return 1 + spec_idx;
}

static bool scan_voocphy_set_fastchg_current(unsigned long fn, struct voocphy_desc *vd)
{
	struct vp_scan_ws *ws;
	u32 base_mask = 1u << 0;
	int ninsns = 0, i, r;
	int e1_max = -1, e1_ap = -1, e1_temp = -1, e1_full = -1, e1_spec = -1;
	bool e1_has_full_str = false;
	struct vp_oset s_min = { .n = 0 };
	int e2_expect = -1, e2_spec = -1, expect_idx = 0;
	int final_spec = -1;
	bool e1_ok, ok = false;

	ws = kzalloc(sizeof(*ws), GFP_KERNEL);
	if (!ws)
		return false;

	if (!rd_u32_checked(fn, &ws->w[0]) || !a64_entry_ok(ws->w[0]))
		goto out;
	ninsns = 1;
	for (i = 1; i < VP_SCAN_MAX_INSNS; i++) {
		if (!rd_u32_checked(fn + (unsigned long)i * 4, &ws->w[i]))
			break;
		ninsns = i + 1;
		if (i >= 32 && (ws->w[i] == 0xD65F03C0u || ws->w[i] == 0xD65F0FFFu))
			break; /* ret / retab */
	}
	if (ninsns < 16)
		goto out;

	for (i = 0; i < ninsns && i < 32; i++) {
		if ((ws->w[i] & 0xFFE0FFE0u) == 0xAA0003E0u) {
			u32 rm = (ws->w[i] >> 16) & 0x1Fu;
			u32 rd = ws->w[i] & 0x1Fu;

			if (rd < 31 && rm < 31 && (base_mask & (1u << rm)))
				base_mask |= (1u << rd);
		}
	}

	/* Engine 1: printk 格式串语义反推 */
	for (r = 0; r < 31; r++)
		ws->ldr_off[r] = -1;

	for (i = 0; i < ninsns; i++) {
		u32 insn = ws->w[i];
		unsigned long pc = fn + (unsigned long)i * 4;

		if ((insn & 0x9F000000u) == 0x90000000u) {
			u32 rd = insn & 0x1Fu;

			if (rd < 31) {
				ws->adrp_pc[rd] = pc;
				ws->adrp_insn[rd] = insn;
				ws->str_addr[rd] = 0;
			}
		} else if ((insn & 0xFFC00000u) == 0x91000000u) {
			u32 rn = (insn >> 5) & 0x1Fu;
			u32 rd = insn & 0x1Fu;

			if (rd < 31 && rn < 31 && ws->adrp_insn[rn] != 0)
				ws->str_addr[rd] = decode_adrp_add(ws->adrp_pc[rn],
								   ws->adrp_insn[rn], insn);
		} else if ((insn & 0xFFC00000u) == 0xB9400000u) {
			u32 rn = (insn >> 5) & 0x1Fu;
			u32 rt = insn & 0x1Fu;
			int off = (int)(((insn >> 10) & 0xFFFu) * 4);

			if (rt < 31)
				ws->ldr_off[rt] = ((base_mask & (1u << rn)) && vp_off_ok(off)) ? off : -1;
		} else if ((insn & 0xFFE0FFE0u) == 0x2A0003E0u) {
			u32 rm = (insn >> 16) & 0x1Fu;
			u32 rd = insn & 0x1Fu;

			if (rd < 31 && rm < 31)
				ws->ldr_off[rd] = ws->ldr_off[rm];
		} else if ((insn & 0xFC000000u) == 0x94000000u) {
			if (kaddr_valid(ws->str_addr[0]) &&
			    rd_str(ws->fmt_buf, (const void *)ws->str_addr[0],
				   sizeof(ws->fmt_buf)) == 0) {
				if (strstr(ws->fmt_buf, "max_curr[") &&
				    strstr(ws->fmt_buf, "ap_curr[") &&
				    strstr(ws->fmt_buf, "temp_curr[")) {
					int rm = vp_fmt_arg_reg(ws->fmt_buf, "max_curr[");
					int ra = vp_fmt_arg_reg(ws->fmt_buf, "ap_curr[");
					int rt = vp_fmt_arg_reg(ws->fmt_buf, "temp_curr[");
					int rf = vp_fmt_arg_reg(ws->fmt_buf, "full_limit[");

					if (rm >= 1 && rm <= 7)
						e1_max = ws->ldr_off[rm];
					if (ra >= 1 && ra <= 7)
						e1_ap = ws->ldr_off[ra];
					if (rt >= 1 && rt <= 7)
						e1_temp = ws->ldr_off[rt];
					if (rf >= 1 && rf <= 7) {
						e1_has_full_str = true;
						e1_full = ws->ldr_off[rf];
					}
				} else if (strstr(ws->fmt_buf, "batt_spec_curr[")) {
					int rs = vp_fmt_arg_reg(ws->fmt_buf, "batt_spec_curr[");

					if (rs >= 1 && rs <= 7 && ws->ldr_off[rs] >= 0) {
						e1_spec = ws->ldr_off[rs];
					} else if (rs >= 1 && rs <= 7) {
						int k;

						for (k = i + 1; k < i + 5 && k < ninsns; k++) {
							if ((ws->w[k] & 0xFFC00000u) == 0xB9400000u) {
								u32 rn = (ws->w[k] >> 5) & 0x1Fu;
								u32 rt = ws->w[k] & 0x1Fu;
								int off = (int)(((ws->w[k] >> 10) & 0xFFFu) * 4);

								if ((base_mask & (1u << rn)) &&
								    (int)rt == rs && vp_off_ok(off)) {
									e1_spec = off;
									break;
								}
							}
						}
					}
				}
			}
			for (r = 0; r <= 7; r++) {
				ws->adrp_insn[r] = 0;
				ws->str_addr[r] = 0;
				ws->ldr_off[r] = -1;
			}
		}
	}

	/* Engine 2: 31 寄存器数据流 min() 汇聚演算 */
	for (i = 0; i < ninsns && i < 160; i++) {
		u32 insn = ws->w[i];

		if ((insn & 0xFFC00000u) == 0xB9400000u) {
			u32 rn = (insn >> 5) & 0x1Fu;
			u32 rt = insn & 0x1Fu;
			int off = (int)(((insn >> 10) & 0xFFFu) * 4);

			if (rt < 31) {
				ws->srcs[rt].n = 0;
				if ((base_mask & (1u << rn)) && vp_off_ok(off))
					vp_oset_add(&ws->srcs[rt], off);
			}
		} else if ((insn & 0xFFE0FFE0u) == 0x2A0003E0u) {
			u32 rm = (insn >> 16) & 0x1Fu;
			u32 rd = insn & 0x1Fu;

			if (rd < 31 && rm < 31)
				ws->srcs[rd] = ws->srcs[rm];
		} else if ((insn & 0xFFE00C00u) == 0x1A800000u) {
			u32 cond = (insn >> 12) & 0xFu;
			u32 rd = insn & 0x1Fu;
			u32 rn = (insn >> 5) & 0x1Fu;
			u32 rm = (insn >> 16) & 0x1Fu;

			if (rd < 31 && rn < 31 && rm < 31 && cond <= 0xDu)
				vp_oset_merge(&ws->srcs[rd], &ws->srcs[rn], &ws->srcs[rm]);
		} else if ((insn & 0xFFC00000u) == 0xB9000000u) {
			u32 rn = (insn >> 5) & 0x1Fu;
			u32 rt = insn & 0x1Fu;
			int off = (int)(((insn >> 10) & 0xFFFu) * 4);

			if (e2_expect < 0 && rt < 31 && (base_mask & (1u << rn)) &&
			    vp_off_ok(off) && ws->srcs[rt].n >= 3 &&
			    !vp_oset_has(&ws->srcs[rt], off)) {
				s_min = ws->srcs[rt];
				e2_expect = off;
				expect_idx = i;
				break;
			}
		}
	}

	if (e2_expect >= 0) {
		int k;

		for (k = expect_idx + 1; k < expect_idx + 32 && k + 1 < ninsns; k++) {
			if ((ws->w[k] & 0xFFC00000u) == 0xB9400000u &&
			    (ws->w[k + 1] & 0xFF000000u) == 0x34000000u) {
				u32 rn = (ws->w[k] >> 5) & 0x1Fu;
				u32 rt = ws->w[k] & 0x1Fu;
				int off = (int)(((ws->w[k] >> 10) & 0xFFFu) * 4);

				if ((base_mask & (1u << rn)) && (ws->w[k + 1] & 0x1Fu) == rt &&
				    vp_off_ok(off) && !vp_oset_has(&s_min, off) &&
				    off != e2_expect) {
					e2_spec = off;
					break;
				}
			}
		}
	}

	/* 双引擎交叉验证门禁（Fail-Closed） */
	e1_ok = vp_off_ok(e1_max) && vp_off_ok(e1_ap) && vp_off_ok(e1_temp) &&
		(!e1_has_full_str || vp_off_ok(e1_full));
	if (e1_spec >= 0 && e2_spec >= 0) {
		if (e1_spec != e2_spec)
			goto out;
		final_spec = e1_spec;
	} else if (e2_spec >= 0) {
		final_spec = e2_spec;
	} else if (e1_spec >= 0) {
		final_spec = e1_spec;
	}

	if (e1_ok && e2_expect >= 0 && final_spec >= 0) {
		if (!vp_oset_has(&s_min, e1_max) || !vp_oset_has(&s_min, e1_ap) ||
		    !vp_oset_has(&s_min, e1_temp))
			goto out;
		if (e1_has_full_str && !vp_oset_has(&s_min, e1_full))
			goto out;
		if (e1_max == e1_ap || e1_max == e1_temp || e1_ap == e1_temp ||
		    final_spec == e1_max || final_spec == e1_ap || final_spec == e1_temp ||
		    final_spec == e2_expect || e2_expect == e1_max || e2_expect == e1_ap ||
		    e2_expect == e1_temp)
			goto out;
		if (e1_full >= 0 && (e1_full == e1_max || e1_full == e1_ap || e1_full == e1_temp ||
				     e1_full == final_spec || e1_full == e2_expect))
			goto out;

		vd->fn_addr = fn;
		vd->off_max = e1_max;
		vd->off_ap = e1_ap;
		vd->off_full = e1_full;
		vd->off_temp = e1_temp;
		vd->off_expect = e2_expect;
		vd->off_spec = final_spec;
		ok = true;
	} else if (!e1_ok && e1_max < 0 && e2_expect >= 0 && e2_spec >= 0 &&
		   (s_min.n == 3 || s_min.n == 4)) {
		vd->fn_addr = fn;
		vd->off_max = s_min.offs[0];
		vd->off_ap = s_min.offs[1];
		vd->off_full = (s_min.n == 4) ? s_min.offs[2] : -1;
		vd->off_temp = (s_min.n == 4) ? s_min.offs[3] : s_min.offs[2];
		vd->off_expect = e2_expect;
		vd->off_spec = e2_spec;
		ok = true;
	}
out:
	kfree(ws);
	return ok;
}

/* ============================================================================
 * 动态安全边界（首次从当前设备生效的策略表提取）
 * ==========================================================================*/
static void detect_bounds_locked(unsigned long ptr, struct strat_desc *sd, int max_val)
{
	unsigned long rows_ptr = 0;
	s32 row[5];
	int i, min_l = 0x7fffffff, max_l = -1, max_t = -1;

	if (sd->bounds.ready || !kaddr_valid(ptr) || (ptr & 7))
		return;

	if (!rd_u64_checked(ptr + (unsigned long)sd->rows_off, &rows_ptr) ||
	    !kaddr_valid(rows_ptr) || (rows_ptr & 3))
		return;

	for (i = 0; i < CGCL_MAX_ROWS; i++) {
		if (rd_mem(row, (const void *)(rows_ptr + (unsigned long)i * CGCL_ROW_SZ),
			   CGCL_ROW_SZ) != 0)
			break;
		if (row[0] < -400 || row[0] > 700 ||
		    row[1] <= row[0] || row[1] > 750 ||
		    row[2] <= 0 || row[2] > max_val ||
		    row[3] < 0 || row[3] >= CGCL_MAX_ROWS ||
		    row[4] < 0 || row[4] >= CGCL_MAX_ROWS) {
			break;
		}
		if (row[2] < min_l)
			min_l = row[2];
		if (row[2] > max_l)
			max_l = row[2];
		if (row[1] > max_t)
			max_t = row[1];
		if (row[3] == i && i > 0) {
			i++;
			break;
		}
	}

	if (i < 2 || min_l > max_l || max_t < 350)
		return;

	sd->bounds.num_rows = i;
	sd->bounds.min_level = min_l;
	sd->bounds.max_level = max_l;
	sd->bounds.safe_temp_max = max_t;
	sd->bounds.ready = true;
	pr_info("svooc_tune: bounds detected rows=%d level=[%d..%d] safe_temp_max=%d\n",
		i, min_l, max_l, max_t);
}

/* ============================================================================
 * 用户态配置与热加载
 * ==========================================================================*/
struct tune_step {
	int temp_max; /* 0.1°C */
	int level;
};

struct tune_cfg {
	int n_steps;
	struct tune_step steps[MAX_CFG_STEPS];
	int probe_hold_s;   /* 稳态试探升档等待秒数 */
	int hyst_temp;      /* 回升滞回 (0.1°C) */
	int max_slope;      /* 升档允许的最大温升速率 (0.1°C/min) */
	int max_safe_temp;  /* 超过该目标壳温/温度自动退回原厂 (0.1°C) */
	int batt_max_temp;  /* 真实电池温度兜底红线 (0.1°C) */
	int cool_hyst;      /* 触顶后冷却回差：降温该幅度后才恢复接管 (0.1°C, 0=关闭) */
	int stop_soc;       /* 高电量退出接管阈值 (%, 100=不按电量退出) */
	int ctrl_mode;      /* 0 = 曲线直控, 1 = IPA/FAS 闭环平滑控温 */
	int target_temp;    /* 闭环稳态目标温度 (0.1°C, 默认 425 = 42.5°C) */
	int pid_profile;    /* 闭环阻尼档位: 0=温柔(Eco), 1=均衡(Balanced), 2=激进(Turbo) */
};

static struct tune_cfg g_active_cfg = {
	.n_steps = 4,
	.steps = {
		{ .temp_max = 405, .level = 22 },
		{ .temp_max = 415, .level = 18 },
		{ .temp_max = 425, .level = 15 },
		{ .temp_max = 435, .level = 12 },
	},
	.probe_hold_s = 12,
	.hyst_temp = 4,
	.max_slope = 15,
	.max_safe_temp = 470,
	.batt_max_temp = 470,
	.cool_hyst = 15,
	.stop_soc = 80,
	.ctrl_mode = 1,
	.target_temp = 425,
	.pid_profile = 1,
};

static bool enable;
static int enable_set(const char *val, const struct kernel_param *kp);
static int enable_get(char *buf, const struct kernel_param *kp);
static const struct kernel_param_ops enable_ops = {
	.set = enable_set,
	.get = enable_get,
};
module_param_cb(enable, &enable_ops, &enable, 0644);
MODULE_PARM_DESC(enable, "1 = enable probing ladder; 0 = stock (default 0)");

static char cfg_steps[128] = "405:22,415:18,425:15,435:12";
module_param_string(cfg_steps, cfg_steps, sizeof(cfg_steps), 0644);
MODULE_PARM_DESC(cfg_steps, "comma-separated temp01:level pairs, e.g. 405:22,415:18,425:15,435:12");

static int probe_hold_s = 12;
module_param(probe_hold_s, int, 0644);
MODULE_PARM_DESC(probe_hold_s, "seconds to hold before probing higher level");

static int hyst_temp = 4;
module_param(hyst_temp, int, 0644);
MODULE_PARM_DESC(hyst_temp, "temperature hysteresis in 0.1C before probing up");

static int max_slope = 15;
module_param(max_slope, int, 0644);
MODULE_PARM_DESC(max_slope, "max allowed shell_temp slope (0.1C/min) to probe up");

static int max_safe_temp = 470;
module_param(max_safe_temp, int, 0644);
MODULE_PARM_DESC(max_safe_temp, "fallback to stock when target temp >= max_safe_temp (0.1C, default 470)");

static int batt_max_temp = 470;
module_param(batt_max_temp, int, 0644);
MODULE_PARM_DESC(batt_max_temp, "fallback to stock when real batt_temp >= batt_max_temp (0.1C, default 470)");

static int cool_hyst = 15;
module_param(cool_hyst, int, 0644);
MODULE_PARM_DESC(cool_hyst, "cooldown hysteresis in 0.1C after hitting max_safe_temp/batt_max_temp (default 15 = 1.5C, 0 = off)");

static int stop_soc = 80;
module_param(stop_soc, int, 0644);
MODULE_PARM_DESC(stop_soc, "stop takeover when battery SOC >= stop_soc (1..100, default 80)");

static int ap_max_temp = 680;
module_param(ap_max_temp, int, 0644);
MODULE_PARM_DESC(ap_max_temp, "ap_ntc spoof ceiling in 0.1C (default 680 = 68.0C, 0 = disabled)");

static bool bypass_led_on;
module_param(bypass_led_on, bool, 0644);
MODULE_PARM_DESC(bypass_led_on, "ignore LED_ON_VOTER screen-on current throttling (default 0)");

static bool bypass_smart_chg = true;
module_param(bypass_smart_chg, bool, 0644);
MODULE_PARM_DESC(bypass_smart_chg, "ignore BCC_VOTER / SLOW_CHG_VOTER smart/night throttling (default 1)");

static bool bypass_full_limit = true;
module_param(bypass_full_limit, bool, 0644);
MODULE_PARM_DESC(bypass_full_limit, "conditionally relax voocphy full_limit when vbat < 4380mV and below redlines (default 1)");

static int ctrl_mode = 1;
module_param(ctrl_mode, int, 0644);
MODULE_PARM_DESC(ctrl_mode, "0 = curve direct control, 1 = IPA/FAS closed-loop smooth thermal control (default 1)");

static int target_temp = 425;
module_param(target_temp, int, 0644);
MODULE_PARM_DESC(target_temp, "closed-loop target steady temperature in 0.1C (350..470, default 425 = 42.5C)");

static int pid_profile = 1;
module_param(pid_profile, int, 0644);
MODULE_PARM_DESC(pid_profile, "closed-loop PID damping profile: 0=eco, 1=balanced (default), 2=turbo");

static char cfg_curve[384] = "";
module_param_string(cfg_curve, cfg_curve, sizeof(cfg_curve), 0644);
MODULE_PARM_DESC(cfg_curve, "SVOOC curve: temp01:ma[:hyst01],... (empty = legacy cfg_steps)");

static char cfg_puc_curve[384] = "";
module_param_string(cfg_puc_curve, cfg_puc_curve, sizeof(cfg_puc_curve), 0644);
MODULE_PARM_DESC(cfg_puc_curve, "PPS/UFCS curve: temp01:ma[:hyst01],... (empty = fallback cfg_curve)");

struct curve_pt {
	int temp; /* 0.1C */
	int ma;   /* mA */
	int hyst; /* 0.1C */
};

struct curve_tbl {
	int n_pts;
	struct curve_pt pts[MAX_CURVE_PTS];
};

static struct curve_tbl g_svooc_curve;
static struct curve_tbl g_puc_curve;
static int vp_cur_idx = -1;
static int puc_cur_idx = -1;

/* 探进式状态机运行时状态 */
static int sm_cur_idx = -1;
static int sm_last_temp;
static u64 sm_last_temp_ts_ns;
static bool sm_soc_latched;
static u64 sm_hold_start_ns;
static u64 sm_slope_ts_ns;
static int sm_slope_temp;
static int sm_last_slope;
static bool sm_slope_ready;
static int sm_last_out;
static int g_puc_seen_max_ma;
static atomic_t g_cached_soc = ATOMIC_INIT(100);
static atomic_t g_cached_btemp = ATOMIC_INIT(480);
static atomic_t g_cached_vbat = ATOMIC_INIT(4500);
static atomic_t g_vbat_valid = ATOMIC_INIT(0);
static atomic64_t g_vbat_ts_ns = ATOMIC64_INIT(0);
static atomic_t g_cached_shell_temp = ATOMIC_INIT(0);
static atomic_t g_cached_ap_temp = ATOMIC_INIT(0);
static atomic64_t g_ap_ts_ns = ATOMIC64_INIT(0);
static atomic_t g_cached_ibat_ma = ATOMIC_INIT(0);
static atomic_t g_cached_pwr_mw = ATOMIC_INIT(0);
static atomic_t g_cached_charging = ATOMIC_INIT(0);
static atomic_t g_psy_valid = ATOMIC_INIT(0);
static atomic_t sm_stemp_latched = ATOMIC_INIT(0);
static atomic_t sm_btemp_latched = ATOMIC_INIT(0);
static atomic_t stat_calls = ATOMIC_INIT(0);
static atomic_t stat_overrides = ATOMIC_INIT(0);

/* IPA/FAS 闭环平滑控温状态（由 tune_lock 保护，纯整数定点运算） */
#define FAS_WIN_N 6
struct fas_sample {
	u64 ts_ns;
	int stemp; /* 0.1C, <=0 表示无拟合壳温 */
	int btemp; /* 0.1C */
};

static struct fas_sample fas_ring[FAS_WIN_N];
static int fas_ring_head;
static int fas_ring_cnt;
static u64 fas_last_ts_ns;
static int fas_out_ma;     /* 高精度内部输出 (mA, 800..12000) */
static int fas_ieq_ma;     /* 在线辨识的零斜率热平衡电流 I_eq (mA) */
static int fas_slope;      /* 当前 12s 滑窗主导温升斜率 (0.1C/min) */
static bool fas_ext_heat;  /* 外部热扰动标志（如边玩大型游戏边充） */
static int g_unplug_ticks; /* 连续非充电计数（防 SVOOC 握手切换 1 拍抖动误清状态） */

static void fas_reset_locked(void)
{
	fas_ring_head = 0;
	fas_ring_cnt = 0;
	fas_last_ts_ns = 0;
	fas_out_ma = 0;
	fas_ieq_ma = 0;
	fas_slope = 0;
	fas_ext_heat = false;
}

static void fas_push_sample_locked(u64 now_ns, int raw_stemp, int btemp)
{
	struct fas_sample *oldest;
	u64 dt_ns;
	int dt_s, sl_s = 0, sl_b = 0;

	if (fas_ring_cnt > 0) {
		int prev_idx = (fas_ring_head + FAS_WIN_N - 1) % FAS_WIN_N;

		if (now_ns < fas_ring[prev_idx].ts_ns ||
		    (now_ns - fas_ring[prev_idx].ts_ns) < 1800000000ULL)
			return;
	}
	fas_ring[fas_ring_head].ts_ns = now_ns;
	fas_ring[fas_ring_head].stemp = raw_stemp;
	fas_ring[fas_ring_head].btemp = btemp;
	fas_ring_head = (fas_ring_head + 1) % FAS_WIN_N;
	if (fas_ring_cnt < FAS_WIN_N)
		fas_ring_cnt++;

	if (fas_ring_cnt < 2) {
		fas_slope = 0;
		return;
	}
	oldest = &fas_ring[(fas_ring_head + FAS_WIN_N - fas_ring_cnt) % FAS_WIN_N];
	if (now_ns <= oldest->ts_ns)
		return;
	dt_ns = now_ns - oldest->ts_ns;
	dt_s = (int)(dt_ns / 1000000000ULL);
	/* 至少累计 8 秒窗口再计算斜率，避免刚插电 2s 内 0.1°C 量化步进放大成虚假尖峰 */
	if (dt_s < 8) {
		fas_slope = 0;
		return;
	}

	sl_b = ((btemp - oldest->btemp) * 60) / dt_s;
	if (raw_stemp > 0 && raw_stemp <= 750 && oldest->stemp > 0 && oldest->stemp <= 750) {
		sl_s = ((raw_stemp - oldest->stemp) * 60) / dt_s;
		fas_slope = (sl_s > sl_b) ? sl_s : sl_b;
	} else {
		fas_slope = sl_b;
	}
	fas_slope = clamp(fas_slope, -100, 150);
}

/*
 * 在线热平衡辨识 + 跳动惩罚滚动时域 MPC（调用方已持有 tune_lock，纯整数闭式解）
 * 目标函数: min_I  w_T * (I - I_mpc)^2 + lambda_jitter * (I - I_prev)^2
 * 物理含义: 低温段吃满热容，中温段按热惯性软着陆至辨识平衡点 I_eq，稳态段死区锁流最小化 I^2R 损耗
 */
static int fas_step_locked(u64 now_ns, int raw_stemp, int btemp,
			   int cur_max_100, int hw_cap_100)
{
	bool has_shell = (raw_stemp > 0 && raw_stemp <= 750);
	int tgt_main, tgt_batt, tgt_ap, e, e_batt, e_ap;
	int ap_t, ap_ceil, pwr_mw, pwr_w, ibat_ma;
	u64 ap_ts, min_dt_ns;
	int hw_cap_ma, ieq_obs, i_mpc, i_star, delta_ma;
	int w_t, lam, slew_up, slew_dn, prof;
	bool slope_valid;

	hw_cap_ma = clamp(hw_cap_100, 8, 120) * 100;
	fas_push_sample_locked(now_ns, raw_stemp, btemp);

	if (fas_out_ma <= 0) {
		int init_100 = (cur_max_100 >= 25 && cur_max_100 <= hw_cap_100) ?
			       cur_max_100 : hw_cap_100;
		fas_out_ma = init_100 * 100;
		fas_ieq_ma = clamp((hw_cap_ma * 65) / 100, 2200, hw_cap_ma);
		fas_last_ts_ns = now_ns;
		return clamp((fas_out_ma + 50) / 100, 8, hw_cap_100);
	}

	/* 1. 多通道最小热裕量融合（有拟合壳温三通道，无拟合壳温自动退化为电芯+主板双通道） */
	tgt_main = clamp(g_active_cfg.target_temp, 350, 470);
	if (tgt_main > g_active_cfg.max_safe_temp - 5)
		tgt_main = g_active_cfg.max_safe_temp - 5;

	if (has_shell) {
		e = tgt_main - raw_stemp;
		tgt_batt = tgt_main + 10;
		if (tgt_batt > g_active_cfg.batt_max_temp - 15)
			tgt_batt = g_active_cfg.batt_max_temp - 15;
		e_batt = tgt_batt - btemp;
		if (e_batt < e)
			e = e_batt;
	} else {
		tgt_batt = tgt_main;
		if (tgt_batt > g_active_cfg.batt_max_temp - 10)
			tgt_batt = g_active_cfg.batt_max_temp - 10;
		e = tgt_batt - btemp;
	}

	ap_ceil = READ_ONCE(ap_max_temp);
	ap_t = atomic_read(&g_cached_ap_temp);
	ap_ts = (u64)atomic64_read(&g_ap_ts_ns);
	if (ap_ceil > 0 && ap_t > 100 && ap_t <= 1050 &&
	    ap_ts != 0 && now_ns >= ap_ts && (now_ns - ap_ts) < 15000000000ULL) {
		tgt_ap = clamp(ap_ceil - 40, 420, 710);
		e_ap = (tgt_ap - ap_t) / 3;
		if (e_ap < e)
			e = e_ap;
	}

	/* 决策周期：稳态/过渡段 5s 滤除高频微噪；低温冲刺或超温/外热时 2s 快速响应 */
	min_dt_ns = (e >= 25 || e < -10 || fas_ext_heat) ? 2000000000ULL : 5000000000ULL;
	if (fas_last_ts_ns != 0 && now_ns >= fas_last_ts_ns &&
	    (now_ns - fas_last_ts_ns) < min_dt_ns) {
		if (fas_out_ma > hw_cap_ma)
			fas_out_ma = hw_cap_ma;
		return clamp((fas_out_ma + 50) / 100, 8, hw_cap_100);
	}
	fas_last_ts_ns = now_ns;

	/* 2. 表观发热/功率比 k_obs 检测外部热扰动（边玩大型游戏等 SoC 额外放热） */
	pwr_mw = atomic_read(&g_cached_pwr_mw);
	pwr_w = pwr_mw / 1000;
	if (pwr_w < 10)
		pwr_w = 10;
	slope_valid = (fas_ring_cnt >= 4);
	if (slope_valid && e <= 15 && fas_slope >= 18 && ((fas_slope * 100) / pwr_w) >= 90) {
		fas_ext_heat = true;
	} else if (fas_ext_heat && (e >= 15 || fas_slope <= 10)) {
		fas_ext_heat = false;
	}

	/* 3. 在线辨识当前环境+负载下的真实零斜率热平衡电流 I_eq（仅在执行器未饱和且斜率有效时更新） */
	ibat_ma = atomic_read(&g_cached_ibat_ma);
	if (slope_valid) {
		bool actuator_sat = (ibat_ma > 500 && ibat_ma + 1800 < fas_out_ma);

		if (!actuator_sat || fas_slope > 0) {
			/* 灵敏度模型: 每 1000mA 约对应 1.0°C/min 斜率变化 -> I_eq_obs = I_now - slope * 100 */
			ieq_obs = clamp(fas_out_ma - fas_slope * 100, 800, hw_cap_ma);
			if (fas_ext_heat)
				fas_ieq_ma = (fas_ieq_ma + ieq_obs) / 2;
			else
				fas_ieq_ma = (fas_ieq_ma * 3 + ieq_obs) / 4;
		}
	}

	/* 4. 稳态锁流死区（±0.3°C 且斜率平稳且无外热扰动）：指令电流纹丝不动，将跳动 I^2R 损耗压至 <0.5% */
	if (!fas_ext_heat && e >= -2 && e <= 3 && fas_slope >= -4 && fas_slope <= 4) {
		if (fas_out_ma > hw_cap_ma)
			fas_out_ma = hw_cap_ma;
		return clamp((fas_out_ma + 50) / 100, 8, hw_cap_100);
	}

	/* 5. 三段温区增益调度计算 MPC 目标电流 I_mpc（含升降温非对称前瞻阻尼） */
	prof = clamp(g_active_cfg.pid_profile, 0, 2);
	if (e >= 25) {
		/* 低温热容区（距目标 >= 2.5°C）：轻阻尼吃满机身热容 */
		int d_cold = (fas_slope > 0) ? (fas_slope * 25) : 0;

		i_mpc = clamp(hw_cap_ma - d_cold, fas_ieq_ma, hw_cap_ma);
	} else if (e > 0) {
		/* 中温软着陆过渡区（0 < e < 2.5°C）：按热惯性平滑贴近 I_eq，负斜率阻尼减半防二次过冲 */
		int k_land = (prof == 0) ? 75 : (prof == 2 ? 120 : 95);
		int d_pen = (fas_slope > 0) ? (fas_slope * 70) : (fas_slope * 25);

		i_mpc = clamp(fas_ieq_ma + e * k_land - d_pen, 800, hw_cap_ma);
	} else {
		/* 超温敏感区（e <= 0）：重比例 + 重正斜率刹车，快速收敛回目标温 */
		int k_over = (prof == 0) ? 160 : (prof == 2 ? 130 : 145);
		int d_pen = (fas_slope > 0) ? (fas_slope * 110) : (fas_slope * 30);

		i_mpc = clamp(fas_ieq_ma + e * k_over - d_pen, 800, hw_cap_ma);
	}

	/* 6. 显式跳动惩罚二次最优闭式解: I* = (w_T * I_mpc + lam * I_prev) / (w_T + lam) */
	if (prof == 0) {
		w_t = 2; lam = 5; slew_up = 200; slew_dn = 300;
	} else if (prof == 2) {
		w_t = 5; lam = 3; slew_up = 400; slew_dn = 350;
	} else {
		w_t = 3; lam = 4; slew_up = 300; slew_dn = 300;
	}
	if (e >= 25 && slew_up < 600)
		slew_up = 600;
	if (fas_ext_heat) {
		w_t = 6; lam = 2;
		slew_up = 0;
		slew_dn = 600;
	} else if (e < -15) {
		w_t = 6; lam = 2;
		slew_dn = 500;
	}

	i_star = (w_t * i_mpc + lam * fas_out_ma) / (w_t + lam);
	delta_ma = clamp(i_star - fas_out_ma, -slew_dn, slew_up);
	fas_out_ma = clamp(fas_out_ma + delta_ma, 800, hw_cap_ma);
	return clamp((fas_out_ma + 50) / 100, 8, hw_cap_100);
}

static struct delayed_work psy_poll_dw;
static atomic_t g_unloading = ATOMIC_INIT(0);

/* 过温冷却回差锁存：撞顶后退回原厂，降温 cool_hyst 后自动恢复接管 */
static bool temp_cooldown_active(int stemp, int btemp)
{
	int cool = READ_ONCE(g_active_cfg.cool_hyst);
	int smax = READ_ONCE(g_active_cfg.max_safe_temp);
	int bmax = READ_ONCE(g_active_cfg.batt_max_temp);

	if (stemp > -400 && stemp <= 750) {
		if (stemp >= smax) {
			atomic_set(&sm_stemp_latched, 1);
		} else if (atomic_read(&sm_stemp_latched)) {
			if (cool <= 0 || stemp <= smax - cool)
				atomic_set(&sm_stemp_latched, 0);
		}
	}
	if (btemp > -400 && btemp <= 750) {
		if (btemp >= bmax) {
			atomic_set(&sm_btemp_latched, 1);
		} else if (atomic_read(&sm_btemp_latched)) {
			if (cool <= 0 || btemp <= bmax - cool)
				atomic_set(&sm_btemp_latched, 0);
		}
	}
	return atomic_read(&sm_stemp_latched) || atomic_read(&sm_btemp_latched);
}

static void psy_poll_fn(struct work_struct *work)
{
	struct power_supply *psy;
	union power_supply_propval val;
	bool got_soc = false, got_temp = false, got_vbat = false, got_status = false;
	bool charging = false;
	int cur_vbat = 4500, cur_ibat = 0;
	unsigned long flags;

	if (!READ_ONCE(enable))
		return;

	psy = power_supply_get_by_name("battery");
	if (psy) {
		if (power_supply_get_property(psy, POWER_SUPPLY_PROP_CAPACITY, &val) == 0) {
			atomic_set(&g_cached_soc, val.intval);
			got_soc = true;
		}
		if (power_supply_get_property(psy, POWER_SUPPLY_PROP_TEMP, &val) == 0) {
			atomic_set(&g_cached_btemp, val.intval);
			got_temp = true;
		}
		if (power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &val) == 0) {
			int mv = val.intval > 100000 ? (val.intval / 1000) : val.intval;

			if (mv > 5500)
				mv /= 2;
			if (mv >= 2500 && mv <= 5000) {
				cur_vbat = mv;
				atomic_set(&g_cached_vbat, mv);
				atomic64_set(&g_vbat_ts_ns, (s64)ktime_get_boottime_ns());
				got_vbat = true;
			}
		}
		if (power_supply_get_property(psy, POWER_SUPPLY_PROP_CURRENT_NOW, &val) == 0) {
			int ma = val.intval;

			if (ma < 0)
				ma = -ma;
			if (ma > 50000)
				ma /= 1000;
			if (ma <= 30000)
				cur_ibat = ma;
		}
		if (power_supply_get_property(psy, POWER_SUPPLY_PROP_STATUS, &val) == 0) {
			got_status = true;
			if (val.intval == POWER_SUPPLY_STATUS_CHARGING)
				charging = true;
		}
		power_supply_put(psy);
	}
	if (!got_vbat) {
		atomic_set(&g_cached_vbat, 4500);
		atomic_set(&g_vbat_valid, 0);
	} else {
		atomic_set(&g_vbat_valid, 1);
	}

	/* 仅在无法读取 battery/status 时回退检查 usb/online；若明确为 NOT_CHARGING/FULL（旁路充电或满电停充）绝不误判为充电中 */
	if (!got_status && !charging) {
		psy = power_supply_get_by_name("usb");
		if (psy) {
			if (power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &val) == 0 &&
			    val.intval > 0)
				charging = true;
			power_supply_put(psy);
		}
	}

	atomic_set(&g_cached_ibat_ma, charging ? cur_ibat : 0);
	atomic_set(&g_cached_pwr_mw, (charging && got_vbat) ? ((cur_vbat * cur_ibat) / 1000) : 0);
	atomic_set(&g_cached_charging, charging ? 1 : 0);
	atomic_set(&g_psy_valid, (got_soc && got_temp) ? 1 : 0);

	if (!charging) {
		if (++g_unplug_ticks >= 2) {
			atomic_set(&sm_stemp_latched, 0);
			atomic_set(&sm_btemp_latched, 0);
			atomic_set(&g_cached_shell_temp, 0);
			tune_lock(&flags);
			fas_reset_locked();
			tune_unlock(flags);
		}
	} else {
		g_unplug_ticks = 0;
		if (got_temp) {
			int st = atomic_read(&g_cached_shell_temp);
			int bt = atomic_read(&g_cached_btemp);

			if (st <= 0 || st > 750)
				st = bt;
			temp_cooldown_active(st, bt);
		}
	}

	if (READ_ONCE(enable) && !atomic_read(&g_unloading))
		schedule_delayed_work(&psy_poll_dw, msecs_to_jiffies(2000));
}

static int enable_set(const char *val, const struct kernel_param *kp)
{
	bool v = false;
	int ret;
	unsigned long flags;

	if (atomic_read(&g_unloading))
		return -EBUSY;
	ret = kstrtobool(val, &v);
	if (ret)
		return ret;
	WRITE_ONCE(enable, v);
	if (v) {
		if (!atomic_read(&g_unloading))
			psy_poll_fn(NULL);
	} else {
		cancel_delayed_work_sync(&psy_poll_dw);
		atomic_set(&g_psy_valid, 0);
		atomic_set(&g_cached_charging, 0);
		atomic_set(&g_cached_vbat, 4500);
		atomic_set(&g_cached_ibat_ma, 0);
		atomic_set(&g_cached_pwr_mw, 0);
		atomic_set(&g_vbat_valid, 0);
		tune_lock(&flags);
		fas_reset_locked();
		tune_unlock(flags);
	}
	return 0;
}

static int enable_get(char *buf, const struct kernel_param *kp)
{
	int n = int_str(buf, READ_ONCE(enable) ? 1 : 0);

	buf[n++] = '\n';
	return n;
}

static int parse_steps_str(const char *s, struct tune_step *out, int max_n)
{
	int n = 0;
	const char *p = s;

	while (*p && n < max_n) {
		int t = 0, l = 0;
		bool neg = false;

		while (*p == ' ' || *p == ',' || *p == '\n')
			p++;
		if (!*p)
			break;
		if (*p == '-') {
			neg = true;
			p++;
		}
		if (*p < '0' || *p > '9')
			return -EINVAL;
		while (*p >= '0' && *p <= '9')
			t = t * 10 + (*p++ - '0');
		if (neg)
			t = -t;
		if (*p != ':')
			return -EINVAL;
		p++;
		if (*p < '0' || *p > '9')
			return -EINVAL;
		while (*p >= '0' && *p <= '9')
			l = l * 10 + (*p++ - '0');

		if (t < 200 || t > 600 || l < 1 || l > 100)
			return -EINVAL;
		if (n > 0 && t <= out[n - 1].temp_max)
			return -EINVAL; /* 必须严格按温度升序 */

		out[n].temp_max = t;
		out[n].level = l;
		n++;
	}
	return n > 0 ? n : -EINVAL;
}

static int parse_curve_str(const char *s, struct curve_tbl *out)
{
	int n = 0;
	const char *p = s;

	out->n_pts = 0;
	while (*p == ' ' || *p == ',' || *p == '\n' || *p == '\r')
		p++;
	if (!*p)
		return 0;

	while (*p && n < MAX_CURVE_PTS) {
		int t = 0, ma = 0, hyst = 4;

		while (*p == ' ' || *p == ',' || *p == '\n' || *p == '\r')
			p++;
		if (!*p)
			break;
		if (*p < '0' || *p > '9')
			return -EINVAL;
		while (*p >= '0' && *p <= '9')
			t = t * 10 + (*p++ - '0');
		if (*p != ':')
			return -EINVAL;
		p++;
		if (*p < '0' || *p > '9')
			return -EINVAL;
		while (*p >= '0' && *p <= '9')
			ma = ma * 10 + (*p++ - '0');
		if (*p == ':') {
			p++;
			hyst = 0;
			if (*p < '0' || *p > '9')
				return -EINVAL;
			while (*p >= '0' && *p <= '9')
				hyst = hyst * 10 + (*p++ - '0');
		}
		if (t < 200 || t > 600 || ma < 500 || ma > 12000 || hyst < 0 || hyst > 50)
			return -EINVAL;
		if (n > 0 && t <= out->pts[n - 1].temp)
			return -EINVAL;

		out->pts[n].temp = t;
		out->pts[n].ma = ma;
		out->pts[n].hyst = hyst;
		n++;
	}
	out->n_pts = n;
	return n;
}

/* 纯粹按曲线节点与自带滞回求值（调用方需持有 tune_lock）
 * 语义与原厂普通充电曲线完全一致：
 *   temp < pts[0].temp         -> 保持第 0 档（满速档）
 *   pts[i].temp <= temp < pts[i+1].temp -> 处于第 i 档
 *   降温回升：temp <= pts[idx].temp - pts[idx].hyst -> 退回 idx - 1 档
 */
static int eval_curve_locked(const struct curve_tbl *ct, int temp, int *idx_io)
{
	int idx = *idx_io;

	if (ct->n_pts <= 0)
		return 0;

	if (idx < 0 || idx >= ct->n_pts) {
		idx = 0;
		while (idx + 1 < ct->n_pts && temp >= ct->pts[idx + 1].temp)
			idx++;
	} else {
		while (idx + 1 < ct->n_pts && temp >= ct->pts[idx + 1].temp)
			idx++;
		while (idx > 0) {
			int hyst = ct->pts[idx].hyst > 0 ? ct->pts[idx].hyst : 4;

			if (temp <= ct->pts[idx].temp - hyst)
				idx--;
			else
				break;
		}
	}
	*idx_io = idx;
	return ct->pts[idx].ma;
}

/* 预留热加载接口：写 1 原子校验并切换当前配置，复位状态机 */
static int reload_set(const char *val, const struct kernel_param *kp)
{
	int v = 0, ret = kstrtoint(val, 0, &v);
	struct tune_cfg next;
	struct curve_tbl next_sv, next_puc;
	unsigned long flags;
	int n, n_sv, n_puc, i;

	if (ret)
		return ret;
	if (!v)
		return 0;

	n = parse_steps_str(cfg_steps, next.steps, MAX_CFG_STEPS);
	if (n <= 0) {
		pr_err("svooc_tune: invalid cfg_steps '%s'\n", cfg_steps);
		return -EINVAL;
	}
	n_sv = parse_curve_str(cfg_curve, &next_sv);
	if (n_sv < 0) {
		pr_err("svooc_tune: invalid cfg_curve '%s'\n", cfg_curve);
		return -EINVAL;
	}
	n_puc = parse_curve_str(cfg_puc_curve, &next_puc);
	if (n_puc < 0) {
		pr_err("svooc_tune: invalid cfg_puc_curve '%s'\n", cfg_puc_curve);
		return -EINVAL;
	}
	next.n_steps = n;
	next.probe_hold_s = clamp(READ_ONCE(probe_hold_s), 2, 120);
	next.hyst_temp = clamp(READ_ONCE(hyst_temp), 1, 30);
	next.max_slope = clamp(READ_ONCE(max_slope), 1, 100);
	next.max_safe_temp = clamp(READ_ONCE(max_safe_temp), 350, 500);
	next.batt_max_temp = clamp(READ_ONCE(batt_max_temp), 380, 520);
	next.cool_hyst = clamp(READ_ONCE(cool_hyst), 0, 100);
	next.stop_soc = clamp(READ_ONCE(stop_soc), 1, 100);
	next.ctrl_mode = clamp(READ_ONCE(ctrl_mode), 0, 1);
	next.target_temp = clamp(READ_ONCE(target_temp), 350, 470);
	if (next.target_temp > next.max_safe_temp - 5)
		next.target_temp = next.max_safe_temp - 5;
	next.pid_profile = clamp(READ_ONCE(pid_profile), 0, 2);

	tune_lock(&flags);
	if (g_cgcl.bounds.ready && g_cgcl.bounds.max_level <= 100) {
		for (i = 0; i < next.n_steps; i++)
			next.steps[i].level = clamp(next.steps[i].level,
						    g_cgcl.bounds.min_level,
						    g_cgcl.bounds.max_level);
	}
	g_active_cfg = next;
	g_svooc_curve = next_sv;
	g_puc_curve = next_puc;
	sm_cur_idx = -1;
	vp_cur_idx = -1;
	puc_cur_idx = -1;
	sm_soc_latched = false;
	atomic_set(&sm_stemp_latched, 0);
	atomic_set(&sm_btemp_latched, 0);
	sm_hold_start_ns = 0;
	sm_slope_ts_ns = 0;
	sm_last_slope = 0;
	sm_slope_ready = false;
	sm_last_temp_ts_ns = 0;
	fas_reset_locked();
	tune_unlock(flags);

	pr_info("svooc_tune: hot-reloaded (mode=%d target=%d prof=%d steps=%d sv_curve=%d puc_curve=%d safe_max=%d batt_max=%d cool=%d stop_soc=%d full=%d)\n",
		next.ctrl_mode, next.target_temp, next.pid_profile,
		next.n_steps, next_sv.n_pts, next_puc.n_pts,
		next.max_safe_temp, next.batt_max_temp, next.cool_hyst, next.stop_soc,
		READ_ONCE(bypass_full_limit) ? 1 : 0);
	return 0;
}

static const struct kernel_param_ops reload_ops = { .set = reload_set };
module_param_cb(reload, &reload_ops, NULL, 0200);
MODULE_PARM_DESC(reload, "write 1 to atomically hot-reload config parameters");

static int vp_ok_get(char *buf, const struct kernel_param *kp)
{
	int n = int_str(buf, voocphy_kp_ok ? 1 : 0);

	buf[n++] = '\n';
	return n;
}

static const struct kernel_param_ops vp_ok_ops = { .get = vp_ok_get };
module_param_cb(vp_ok, &vp_ok_ops, NULL, 0444);
MODULE_PARM_DESC(vp_ok, "read: 1 if oplus_voocphy_set_fastchg_current kprobe is active");

static int status_get(char *buf, const struct kernel_param *kp)
{
	int n = 0;
	unsigned long flags;
	int ready, min_l, max_l, smax, idx, ltemp, lout;
	int cmode, ttemp, pprof, fslope, fext;

	tune_lock(&flags);
	{
		const struct cgcl_bounds *b = g_cgcl.bounds.ready ? &g_cgcl.bounds : &g_puc.bounds;

		cmode = g_active_cfg.ctrl_mode;
		ttemp = g_active_cfg.target_temp;
		pprof = g_active_cfg.pid_profile;
		ready = (b->ready || (voocphy_kp_ok && (cmode == 1 || g_svooc_curve.n_pts > 0))) ? 1 : 0;
		min_l = b->min_level;
		max_l = b->max_level;
		smax = b->safe_temp_max;
	}
	idx = (voocphy_kp_ok && (cmode == 1 || g_svooc_curve.n_pts > 0)) ? vp_cur_idx : sm_cur_idx;
	ltemp = sm_last_temp;
	lout = sm_last_out;
	fslope = fas_slope;
	fext = fas_ext_heat ? 1 : 0;
	tune_unlock(flags);

	n += int_str(buf + n, (kp_ok || puc_kp_ok || voocphy_kp_ok) ? 1 : 0);
	buf[n++] = ' ';
	n += int_str(buf + n, ready);
	buf[n++] = ' ';
	n += int_str(buf + n, min_l);
	buf[n++] = ' ';
	n += int_str(buf + n, max_l);
	buf[n++] = ' ';
	n += int_str(buf + n, smax);
	buf[n++] = ' ';
	n += int_str(buf + n, idx);
	buf[n++] = ' ';
	n += int_str(buf + n, ltemp);
	buf[n++] = ' ';
	n += int_str(buf + n, lout);
	buf[n++] = ' ';
	n += int_str(buf + n, atomic_read(&stat_calls));
	buf[n++] = ' ';
	n += int_str(buf + n, atomic_read(&stat_overrides));
	buf[n++] = ' ';
	n += int_str(buf + n, cmode);
	buf[n++] = ' ';
	n += int_str(buf + n, ttemp);
	buf[n++] = ' ';
	n += int_str(buf + n, pprof);
	buf[n++] = ' ';
	n += int_str(buf + n, fslope);
	buf[n++] = ' ';
	n += int_str(buf + n, atomic_read(&g_cached_pwr_mw));
	buf[n++] = ' ';
	n += int_str(buf + n, fext);
	buf[n++] = '\n';
	return n;
}

static const struct kernel_param_ops status_ops = { .get = status_get };
module_param_cb(status, &status_ops, NULL, 0444);
MODULE_PARM_DESC(status, "read: kp_ok bounds_ready min_lvl max_lvl safe_temp_max cur_idx last_temp last_out calls overrides");

/* ============================================================================
 * kretprobe 拦截 cgcl_strategy_get_data(cgcl, out)
 * ==========================================================================*/
struct cgcl_ctx {
	unsigned long cgcl;
	unsigned long out_ptr;
};

static int cgcl_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct cgcl_ctx *ctx = (struct cgcl_ctx *)ri->data;

	ctx->cgcl = (unsigned long)regs->regs[0];
	ctx->out_ptr = (unsigned long)regs->regs[1];
	return 0;
}

static int strategy_ret_common(struct cgcl_ctx *ctx, struct pt_regs *regs,
			       struct strat_desc *sd, bool is_puc)
{
	int ret = (int)regs->regs[0];
	unsigned long flags;
	s32 shell_temp = 0;
	u64 now_ns;
	int out_lvl = -1, i, soc, btemp;

	if (ret < 0 || !kaddr_valid(ctx->cgcl) || (ctx->cgcl & 7) ||
	    !kaddr_valid(ctx->out_ptr) || (ctx->out_ptr & 3))
		return 0;

	atomic_inc(&stat_calls);
	soc = atomic_read(&g_cached_soc);
	btemp = atomic_read(&g_cached_btemp);

	tune_lock(&flags);
	if (!sd->bounds.ready)
		detect_bounds_locked(ctx->cgcl, sd, 15000);

	if (!READ_ONCE(enable) || !sd->bounds.ready || !atomic_read(&g_psy_valid)) {
		tune_unlock(flags);
		return 0;
	}

	/* 高电量自动退出接管（带 3% 滞回防边界抖动） */
	if (g_active_cfg.stop_soc < 100) {
		if (soc >= g_active_cfg.stop_soc) {
			WRITE_ONCE(sm_soc_latched, true);
			sm_cur_idx = -1;
			tune_unlock(flags);
			return 0;
		}
		if (sm_soc_latched && soc > g_active_cfg.stop_soc - 3) {
			tune_unlock(flags);
			return 0;
		}
		WRITE_ONCE(sm_soc_latched, false);
	}

	now_ns = ktime_get_boottime_ns();
	{
		u32 raw_t = 0;
		int ref_t = atomic_read(&g_cached_shell_temp);

		if (!rd_u32_checked(ctx->cgcl + (unsigned long)sd->last_temp_off, &raw_t)) {
			sm_cur_idx = -1;
			tune_unlock(flags);
			return 0;
		}
		shell_temp = (s32)raw_t;

		if (ref_t <= 0 || ref_t > 750)
			ref_t = btemp;
		/* 运行时交叉校验：防止编译器重排导致 last_temp_off 与 cur_lvl_off 互换 */
		if (ref_t >= 100 && abs(shell_temp - ref_t) > 150) {
			u32 raw_alt = 0;
			s32 alt_temp;

			if (rd_u32_checked(ctx->cgcl + (unsigned long)sd->cur_lvl_off, &raw_alt) &&
			    abs((alt_temp = (s32)raw_alt) - ref_t) <= 150) {
				int tmp_off = sd->last_temp_off;

				sd->last_temp_off = sd->cur_lvl_off;
				sd->cur_lvl_off = tmp_off;
				shell_temp = alt_temp;
				pr_info("svooc_tune: auto-swapped temp/lvl offsets (t=%#x lvl=%#x temp=%d ref=%d)\n",
					sd->last_temp_off, sd->cur_lvl_off, shell_temp, ref_t);
			} else {
				/* 两个偏移均读取失败或严重偏离真实参考温度，fail-safe 退回原厂 */
				sm_cur_idx = -1;
				tune_unlock(flags);
				return 0;
			}
		}
	}
	sm_last_temp = shell_temp;
	sm_last_temp_ts_ns = now_ns;

	if (shell_temp < -400 || shell_temp > 750 ||
	    temp_cooldown_active(shell_temp, btemp)) {
		sm_cur_idx = -1;
		tune_unlock(flags);
		return 0;
	}

	if (sm_slope_ts_ns == 0) {
		sm_slope_ts_ns = now_ns;
		sm_slope_temp = shell_temp;
		sm_slope_ready = false;
	} else {
		u64 dt_s = (now_ns - sm_slope_ts_ns) / 1000000000ULL;

		if (dt_s >= 15) {
			sm_last_slope = (int)((shell_temp - sm_slope_temp) * 60 / (s64)dt_s);
			sm_slope_ready = true;
			if (dt_s >= 30) {
				sm_slope_ts_ns = now_ns;
				sm_slope_temp = shell_temp;
			}
		}
	}

	if (sm_cur_idx < 0 || sm_cur_idx >= g_active_cfg.n_steps) {
		sm_cur_idx = g_active_cfg.n_steps - 1;
		for (i = 0; i < g_active_cfg.n_steps; i++) {
			if (shell_temp <= g_active_cfg.steps[i].temp_max) {
				sm_cur_idx = i;
				break;
			}
		}
		sm_hold_start_ns = now_ns;
	} else {
		while (sm_cur_idx < g_active_cfg.n_steps - 1 &&
		       shell_temp > g_active_cfg.steps[sm_cur_idx].temp_max) {
			sm_cur_idx++;
			sm_hold_start_ns = now_ns;
		}
		if (sm_cur_idx > 0) {
			int up_thr = g_active_cfg.steps[sm_cur_idx - 1].temp_max -
				     g_active_cfg.hyst_temp;
			u64 held_s = (now_ns - sm_hold_start_ns) / 1000000000ULL;

			if (shell_temp <= up_thr &&
			    held_s >= (u64)g_active_cfg.probe_hold_s &&
			    sm_slope_ready &&
			    sm_last_slope <= g_active_cfg.max_slope) {
				sm_cur_idx--;
				sm_hold_start_ns = now_ns;
			}
		}
	}

	out_lvl = g_active_cfg.steps[sm_cur_idx].level;
	if (sd->bounds.max_level > 100) {
		int sv_min = g_active_cfg.steps[0].level;
		int sv_max = g_active_cfg.steps[0].level;

		for (i = 1; i < g_active_cfg.n_steps; i++) {
			if (g_active_cfg.steps[i].level < sv_min)
				sv_min = g_active_cfg.steps[i].level;
			if (g_active_cfg.steps[i].level > sv_max)
				sv_max = g_active_cfg.steps[i].level;
		}
		if (sv_max > sv_min)
			out_lvl = sd->bounds.min_level +
				  (out_lvl - sv_min) * (sd->bounds.max_level - sd->bounds.min_level) /
				  (sv_max - sv_min);
		else
			out_lvl = sd->bounds.max_level;
	}
	out_lvl = clamp(out_lvl, sd->bounds.min_level, sd->bounds.max_level);
	sm_last_out = out_lvl;
	tune_unlock(flags);

	if (out_lvl > 0) {
		WRITE_ONCE(*(s32 *)ctx->out_ptr, out_lvl);
		atomic_inc(&stat_overrides);
	}
	return 0;
}

static int cgcl_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct cgcl_ctx *ctx = (struct cgcl_ctx *)ri->data;

	if (voocphy_kp_ok &&
	    (READ_ONCE(g_active_cfg.ctrl_mode) == 1 || READ_ONCE(g_svooc_curve.n_pts) > 0)) {
		int ret = (int)regs->regs[0];
		int soc, btemp, stemp, stop_s, want = 0;
		s32 cur;
		unsigned long flags;

		if (ret < 0 || !kaddr_valid(ctx->out_ptr) || (ctx->out_ptr & 3))
			return 0;
		if (!READ_ONCE(enable) || !atomic_read(&g_psy_valid) || !atomic_read(&g_cached_charging))
			return 0;
		soc = atomic_read(&g_cached_soc);
		btemp = atomic_read(&g_cached_btemp);
		stemp = atomic_read(&g_cached_shell_temp);
		if (stemp <= 0 || stemp > 750)
			stemp = btemp;
		stop_s = READ_ONCE(g_active_cfg.stop_soc);
		if (stop_s < 100 && (soc >= stop_s || (READ_ONCE(sm_soc_latched) && soc > stop_s - 3)))
			return 0;
		if (temp_cooldown_active(stemp, btemp))
			return 0;

		cur = READ_ONCE(*(s32 *)ctx->out_ptr);
		if (cur <= 0)
			return 0;
		tune_lock(&flags);
		if (g_cgcl.bounds.ready) {
			if (g_cgcl.bounds.max_level <= 100)
				want = g_cgcl.bounds.max_level;
			else if (sm_last_out > 0)
				want = min(sm_last_out * 100, g_cgcl.bounds.max_level);
		}
		tune_unlock(flags);
		/* 协同放行：仅在原厂上游档位偏低时向上抬高，绝不反向压低 */
		if (want > cur) {
			WRITE_ONCE(*(s32 *)ctx->out_ptr, want);
			atomic_inc(&stat_overrides);
		}
		return 0;
	}
	return strategy_ret_common(ctx, regs, &g_cgcl, false);
}

static int puc_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct cgcl_ctx *ctx = (struct cgcl_ctx *)ri->data;
	int ret = (int)regs->regs[0];
	unsigned long flags;
	s32 cur_ma = 0, target_ma = 0;
	int temp, soc, btemp, i, lvl, sv_min, sv_max, min_ma, max_ma;
	u64 now_ns;

	if (ret < 0 || !kaddr_valid(ctx->out_ptr) || (ctx->out_ptr & 3))
		return 0;
	if (!READ_ONCE(enable) || !atomic_read(&g_psy_valid))
		return 0;

	soc = atomic_read(&g_cached_soc);
	btemp = atomic_read(&g_cached_btemp);
	cur_ma = READ_ONCE(*(s32 *)ctx->out_ptr);
	if (cur_ma <= 0)
		return 0;

	now_ns = ktime_get_boottime_ns();

	tune_lock(&flags);
	if (cur_ma <= 12000 && cur_ma > g_puc_seen_max_ma)
		g_puc_seen_max_ma = cur_ma;

	if (g_active_cfg.stop_soc < 100) {
		if (soc >= g_active_cfg.stop_soc) {
			WRITE_ONCE(sm_soc_latched, true);
			tune_unlock(flags);
			return 0;
		}
		if (sm_soc_latched && soc > g_active_cfg.stop_soc - 3) {
			tune_unlock(flags);
			return 0;
		}
		WRITE_ONCE(sm_soc_latched, false);
	}

	if (sm_last_temp_ts_ns != 0 &&
	    now_ns >= sm_last_temp_ts_ns &&
	    (now_ns - sm_last_temp_ts_ns) < 15ULL * 1000000000ULL)
		temp = sm_last_temp;
	else
		temp = btemp;

	if (temp < -400 || temp > 750 ||
	    temp_cooldown_active(temp, btemp) ||
	    (g_cgcl.bounds.ready && temp >= g_cgcl.bounds.safe_temp_max)) {
		puc_cur_idx = -1;
		fas_reset_locked();
		tune_unlock(flags);
		return 0;
	}
	if (g_active_cfg.ctrl_mode == 1) {
		int raw_st = atomic_read(&g_cached_shell_temp);
		int hw_cap_100, t100;

		max_ma = g_puc_seen_max_ma > 3000 ? g_puc_seen_max_ma : 5000;
		if (g_cgcl.bounds.ready && g_cgcl.bounds.max_level > 100 &&
		    max_ma > g_cgcl.bounds.max_level)
			max_ma = g_cgcl.bounds.max_level;
		hw_cap_100 = clamp((max_ma + 50) / 100, 8, 120);
		t100 = fas_step_locked(now_ns, raw_st, btemp, (cur_ma + 50) / 100, hw_cap_100);
		target_ma = clamp(t100 * 100, 500, max_ma);
		sm_last_out = t100;
		tune_unlock(flags);
		if (target_ma > 0 && target_ma != cur_ma) {
			WRITE_ONCE(*(s32 *)ctx->out_ptr, target_ma);
			atomic_inc(&stat_overrides);
		}
		return 0;
	}
	if (g_puc_curve.n_pts > 0 || g_svooc_curve.n_pts > 0) {
		const struct curve_tbl *ct = g_puc_curve.n_pts > 0 ? &g_puc_curve : &g_svooc_curve;

		target_ma = eval_curve_locked(ct, temp, &puc_cur_idx);
		max_ma = g_puc_seen_max_ma > 3000 ? g_puc_seen_max_ma : 5000;
		if (g_cgcl.bounds.ready && g_cgcl.bounds.max_level > 100 &&
		    max_ma > g_cgcl.bounds.max_level)
			max_ma = g_cgcl.bounds.max_level;
		target_ma = clamp(target_ma, 500, max_ma);
		tune_unlock(flags);
		if (target_ma > 0 && target_ma != cur_ma) {
			WRITE_ONCE(*(s32 *)ctx->out_ptr, target_ma);
			atomic_inc(&stat_overrides);
		}
		return 0;
	}

	lvl = g_active_cfg.steps[g_active_cfg.n_steps - 1].level;
	for (i = 0; i < g_active_cfg.n_steps; i++) {
		if (temp <= g_active_cfg.steps[i].temp_max) {
			lvl = g_active_cfg.steps[i].level;
			break;
		}
	}
	sv_min = g_active_cfg.steps[0].level;
	sv_max = g_active_cfg.steps[0].level;
	for (i = 1; i < g_active_cfg.n_steps; i++) {
		if (g_active_cfg.steps[i].level < sv_min)
			sv_min = g_active_cfg.steps[i].level;
		if (g_active_cfg.steps[i].level > sv_max)
			sv_max = g_active_cfg.steps[i].level;
	}
	/* 以实测原厂峰值电流为上界（未观察到高电流前保守限制在 5000mA），避免硬编码 11A 越界 */
	max_ma = g_puc_seen_max_ma > 3000 ? g_puc_seen_max_ma : 5000;
	if (g_cgcl.bounds.ready && g_cgcl.bounds.max_level > 100 &&
	    max_ma > g_cgcl.bounds.max_level)
		max_ma = g_cgcl.bounds.max_level;
	min_ma = min(cur_ma, max_ma);
	if (min_ma > 3000)
		min_ma = 3000;
	if (sv_max > sv_min)
		target_ma = min_ma + (lvl - sv_min) * (max_ma - min_ma) / (sv_max - sv_min);
	else
		target_ma = max_ma;
	target_ma = clamp(target_ma, min_ma, max_ma);
	tune_unlock(flags);

	if (target_ma > cur_ma) {
		WRITE_ONCE(*(s32 *)ctx->out_ptr, target_ma);
		atomic_inc(&stat_overrides);
	}
	return 0;
}

/* ============================================================================
 * kprobe 拦截 oplus_voocphy_set_fastchg_current(chip)
 * 直接按用户自定义温度->电流曲线控流，并在低电压/安全温度下条件放宽 full_limit
 * ==========================================================================*/
static int voocphy_pre(struct kprobe *p, struct pt_regs *regs)
{
	unsigned long chip = (unsigned long)regs->regs[0];
	unsigned long flags;
	u64 now_ns;
	int soc, btemp, vbat, raw_stemp, stemp, target_ma, target_100, hw_cap_100;
	u32 temp_curr = 0, spec_curr = 0, cur_max = 0, ap_curr = 0, full_lim = 0;

	if (!READ_ONCE(enable) || !atomic_read(&g_psy_valid) || !atomic_read(&g_cached_charging))
		return 0;
	if (atomic_read(&g_vp_canary) < 0)
		return 0;
	if (!kaddr_valid(chip) || (chip & 7))
		return 0;

	soc = atomic_read(&g_cached_soc);
	btemp = atomic_read(&g_cached_btemp);
	vbat = atomic_read(&g_cached_vbat);
	/* 保留原始拟合壳温用于闭环三通道/双通道自适应判断；无拟合壳温时回退使用电芯温度 */
	raw_stemp = atomic_read(&g_cached_shell_temp);
	stemp = (raw_stemp > 0 && raw_stemp <= 750) ? raw_stemp : btemp;

	now_ns = ktime_get_boottime_ns();

	/* 严守原厂硬件规格上限（fail-closed）：必须成功读取且校验通过才允许接管 */
	if (g_voocphy.off_temp < 0 || g_voocphy.off_spec < 0)
		return 0;
	if (!rd_u32_checked(chip + (unsigned long)g_voocphy.off_temp, &temp_curr) ||
	    temp_curr == 0 || temp_curr > 150) {
		if (atomic_read(&g_vp_canary) == 0) {
			atomic_set(&g_vp_canary, -1);
			WRITE_ONCE(voocphy_kp_ok, false);
			pr_err("svooc_tune: voocphy canary tripped on temp_curr=%u, disabled!\n", temp_curr);
		}
		return 0;
	}
	if (!rd_u32_checked(chip + (unsigned long)g_voocphy.off_spec, &spec_curr) ||
	    spec_curr > 150) {
		if (atomic_read(&g_vp_canary) == 0) {
			atomic_set(&g_vp_canary, -1);
			WRITE_ONCE(voocphy_kp_ok, false);
			pr_err("svooc_tune: voocphy canary tripped on spec_curr=%u, disabled!\n", spec_curr);
		}
		return 0;
	}
	/* 首次运行态全字段只读体检（Canary）：任一字段值异常则永久熔断 voocphy 接管 */
	if (atomic_read(&g_vp_canary) == 0) {
		u32 c_max = 0, c_ap = 0, c_full = 0;
		bool c_ok = rd_u32_checked(chip + (unsigned long)g_voocphy.off_max, &c_max) &&
			    c_max <= 150 &&
			    rd_u32_checked(chip + (unsigned long)g_voocphy.off_ap, &c_ap) &&
			    c_ap <= 150;

		if (c_ok && g_voocphy.off_full >= 0)
			c_ok = rd_u32_checked(chip + (unsigned long)g_voocphy.off_full, &c_full) &&
			       c_full <= 150;
		if (!c_ok) {
			atomic_set(&g_vp_canary, -1);
			WRITE_ONCE(voocphy_kp_ok, false);
			pr_err("svooc_tune: voocphy canary tripped (max=%u ap=%u full=%u), disabled!\n",
			       c_max, c_ap, c_full);
			return 0;
		}
		atomic_set(&g_vp_canary, 1);
	}
	rd_u32_checked(chip + (unsigned long)g_voocphy.off_max, &cur_max);

	hw_cap_100 = (int)temp_curr;
	if (spec_curr > 0 && (int)spec_curr < hw_cap_100)
		hw_cap_100 = (int)spec_curr;
	hw_cap_100 = clamp(hw_cap_100, 5, 120);

	tune_lock(&flags);
	if (g_active_cfg.ctrl_mode == 0 && g_svooc_curve.n_pts <= 0) {
		tune_unlock(flags);
		return 0;
	}
	if (g_active_cfg.stop_soc < 100) {
		if (soc >= g_active_cfg.stop_soc) {
			WRITE_ONCE(sm_soc_latched, true);
			vp_cur_idx = -1;
			fas_reset_locked();
			tune_unlock(flags);
			return 0;
		}
		if (sm_soc_latched && soc > g_active_cfg.stop_soc - 3) {
			vp_cur_idx = -1;
			fas_reset_locked();
			tune_unlock(flags);
			return 0;
		}
		WRITE_ONCE(sm_soc_latched, false);
	}

	sm_last_temp = stemp;
	sm_last_temp_ts_ns = now_ns;

	if (stemp < -400 || stemp > 750 ||
	    temp_cooldown_active(stemp, btemp)) {
		vp_cur_idx = -1;
		fas_reset_locked();
		tune_unlock(flags);
		return 0;
	}

	if (g_active_cfg.ctrl_mode == 1) {
		target_100 = fas_step_locked(now_ns, raw_stemp, btemp, (int)cur_max, hw_cap_100);
		vp_cur_idx = fas_ext_heat ? -2 : 0;
	} else {
		target_ma = eval_curve_locked(&g_svooc_curve, stemp, &vp_cur_idx);
		target_100 = clamp((target_ma + 50) / 100, 5, hw_cap_100);
	}
	sm_last_out = target_100;
	tune_unlock(flags);

	atomic_inc(&stat_calls);

	WRITE_ONCE(*(u32 *)(chip + (unsigned long)g_voocphy.off_max), (u32)target_100);
	if (rd_u32_checked(chip + (unsigned long)g_voocphy.off_ap, &ap_curr) &&
	    ap_curr < (u32)target_100)
		WRITE_ONCE(*(u32 *)(chip + (unsigned long)g_voocphy.off_ap), (u32)target_100);

	/* 条件放宽 full_limit：仅限新鲜有效且非恒压段（vbat < 4.38V），过期或恒压段 100% 放行原厂 */
	if (g_voocphy.off_full >= 0 && READ_ONCE(bypass_full_limit) && atomic_read(&g_vbat_valid)) {
		u64 vbat_ts = (u64)atomic64_read(&g_vbat_ts_ns);

		if (now_ns >= vbat_ts && (now_ns - vbat_ts) < 10ULL * 1000000000ULL &&
		    vbat > 2500 && vbat < VOOCPHY_CV_GUARD_MV &&
		    rd_u32_checked(chip + (unsigned long)g_voocphy.off_full, &full_lim) &&
		    full_lim > 0 && full_lim < (u32)target_100) {
			WRITE_ONCE(*(u32 *)(chip + (unsigned long)g_voocphy.off_full), (u32)target_100);
		}
	}

	atomic_inc(&stat_overrides);
	return 0;
}

static struct kprobe voocphy_kp = {
	.pre_handler = voocphy_pre,
};

static struct kretprobe cgcl_krp = {
	.handler = cgcl_ret,
	.entry_handler = cgcl_entry,
	.data_size = sizeof(struct cgcl_ctx),
	.maxactive = 16,
};

static struct kretprobe puc_krp = {
	.handler = puc_ret,
	.entry_handler = cgcl_entry,
	.data_size = sizeof(struct cgcl_ctx),
	.maxactive = 16,
};

struct tz_ctx {
	struct thermal_zone_device *tz;
	int *temp;
};

static bool tz_kp_ok;
static bool vote_kp_ok;

static int tz_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct tz_ctx *ctx = (struct tz_ctx *)ri->data;

	ctx->tz = (struct thermal_zone_device *)regs->regs[0];
	ctx->temp = (int *)regs->regs[1];
	return 0;
}

static int tz_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct tz_ctx *ctx = (struct tz_ctx *)ri->data;
	int ceil, t, soc, btemp, stop_s, batt_max;

	if (regs_return_value(regs) != 0)
		return 0;
	if (!READ_ONCE(enable) || !atomic_read(&g_psy_valid) || !atomic_read(&g_cached_charging))
		return 0;

	soc = atomic_read(&g_cached_soc);
	btemp = atomic_read(&g_cached_btemp);
	stop_s = READ_ONCE(g_active_cfg.stop_soc);
	batt_max = READ_ONCE(g_active_cfg.batt_max_temp);
	if (stop_s < 100 && (soc >= stop_s || (READ_ONCE(sm_soc_latched) && soc > stop_s - 3)))
		return 0;
	if (btemp >= batt_max || atomic_read(&sm_stemp_latched) || atomic_read(&sm_btemp_latched))
		return 0;

	ceil = READ_ONCE(ap_max_temp);
	if (ceil <= 0)
		return 0;
	if (ceil < 450)
		ceil = 450;
	if (ceil > 750)
		ceil = 750;
	if (!ctx->tz || !ctx->temp || !kaddr_valid((unsigned long)ctx->temp))
		return 0;
	{
		const char *tz_type;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 10, 0)
		tz_type = thermal_zone_device_type(ctx->tz);
#else
		tz_type = ctx->tz->type;
#endif
		if (!tz_type ||
		    (strcmp(tz_type, "ap_ntc") != 0 &&
		     strcmp(tz_type, "sys-therm-0") != 0 &&
		     strcmp(tz_type, "pm7550ba_tz") != 0))
			return 0;
	}
	t = READ_ONCE(*ctx->temp);
	if (t > 10000 && t <= 105000) {
		atomic_set(&g_cached_ap_temp, t / 100);
		atomic64_set(&g_ap_ts_ns, (s64)ktime_get_boottime_ns());
	}
	if (t < ceil * 100)
		WRITE_ONCE(*ctx->temp, 35000);
	return 0;
}

static struct kretprobe tz_krp = {
	.kp.symbol_name = "thermal_zone_get_temp",
	.handler = tz_ret,
	.entry_handler = tz_entry,
	.data_size = sizeof(struct tz_ctx),
	.maxactive = 32,
};

/*
 * 双维度精准劫持内核投票器：
 * 1. 自动探测 struct votable->name 偏移（跨 5.15/6.1/6.6/6.12 通用），
 *    绝不触碰 CHG_DISABLE / WIRED_CHARGING_DISABLE / WIRED_CHARGE_SUSPEND / *_DISABLE，
 *    保证游戏助手旁路供电 (MMI_CHG_VOTER / USER_VOTER) 与电池充电上限截止 (CHG_LIMIT_CHG_VOTER) 100% 正常。
 * 2. 仅在电流类投票器 (VOOC_CURR / PPS_CURR / UFCS_CURR / WIRED_FCC / WIRED_ICL) 与 VOOC_NOT_ALLOW 上，
 *    于未达 stop_soc / batt_max_temp 红线时拦截外部软件降流/禁握票，保留硬件异常与停充白名单。
 */
static atomic_t g_votable_name_off = ATOMIC_INIT(-1);

static bool is_known_votable_name(const char *s)
{
	static const char *const known[] = {
		"VOOC_CURR", "PPS_CURR", "UFCS_CURR", "WIRED_FCC", "WIRED_ICL",
		"VOOC_NOT_ALLOW", "VOOC_DISABLE", "COOL_DOWN", "CHG_DISABLE",
		"WIRED_CHARGING_DISABLE", "WIRED_CHARGE_SUSPEND", "CHG_SUSPEND",
		"FV_MAX", "FV_MIN",
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(known); i++) {
		if (strcmp(s, known[i]) == 0)
			return true;
	}
	return false;
}

static bool get_votable_name(unsigned long votable_ptr, char *out, size_t out_sz)
{
	int off = atomic_read(&g_votable_name_off);
	unsigned long ptr = 0;

	if (!kaddr_valid(votable_ptr) || (votable_ptr & 7))
		return false;

	if (off >= 0) {
		if (rd_mem(&ptr, (const void *)(votable_ptr + (unsigned long)off), sizeof(ptr)) != 0 ||
		    !kaddr_valid(ptr))
			return false;
		if (rd_str(out, (const void *)ptr, out_sz) != 0)
			return false;
		return out[0] != '\0';
	}

	for (off = 0; off < 128; off += sizeof(unsigned long)) {
		if (rd_mem(&ptr, (const void *)(votable_ptr + (unsigned long)off), sizeof(ptr)) != 0 ||
		    !kaddr_valid(ptr))
			continue;
		if (rd_str(out, (const void *)ptr, out_sz) != 0)
			continue;
		if (is_known_votable_name(out)) {
			atomic_cmpxchg(&g_votable_name_off, -1, off);
			return true;
		}
	}
	return false;
}

static bool is_curr_votable(const char *vname)
{
	return strcmp(vname, "VOOC_CURR") == 0 ||
	       strcmp(vname, "PPS_CURR") == 0 ||
	       strcmp(vname, "UFCS_CURR") == 0 ||
	       strcmp(vname, "WIRED_FCC") == 0 ||
	       strcmp(vname, "WIRED_ICL") == 0;
}

static int vote_pre(struct kprobe *p, struct pt_regs *regs)
{
	unsigned long votable_ptr = (unsigned long)regs->regs[0];
	unsigned long client_ptr = (unsigned long)regs->regs[1];
	bool led_on = READ_ONCE(bypass_led_on) || (READ_ONCE(g_active_cfg.ctrl_mode) == 1);
	bool smart_chg = READ_ONCE(bypass_smart_chg) || (READ_ONCE(g_active_cfg.ctrl_mode) == 1);
	char vname[28];
	char cname[28];
	int soc, btemp, stemp, stop_s, batt_max, safe_max;
	bool is_vooc_allow, is_vooc_disable, is_cool_down;

	if (!READ_ONCE(enable) || !atomic_read(&g_psy_valid) ||
	    !atomic_read(&g_cached_charging) || !kaddr_valid(client_ptr))
		return 0;

	soc = atomic_read(&g_cached_soc);
	btemp = atomic_read(&g_cached_btemp);
	stop_s = READ_ONCE(g_active_cfg.stop_soc);
	batt_max = READ_ONCE(g_active_cfg.batt_max_temp);
	if (stop_s < 100 && (soc >= stop_s || (READ_ONCE(sm_soc_latched) && soc > stop_s - 3)))
		return 0;
	if (btemp >= batt_max || atomic_read(&sm_stemp_latched) || atomic_read(&sm_btemp_latched))
		return 0;

	if (!get_votable_name(votable_ptr, vname, sizeof(vname)))
		return 0;

	is_vooc_allow = (strcmp(vname, "VOOC_NOT_ALLOW") == 0);
	is_vooc_disable = (strcmp(vname, "VOOC_DISABLE") == 0);
	is_cool_down = (strcmp(vname, "COOL_DOWN") == 0);
	if (!is_vooc_allow && !is_vooc_disable && !is_cool_down && !is_curr_votable(vname))
		return 0;

	if (rd_str(cname, (const void *)client_ptr, sizeof(cname)) != 0)
		return 0;

	if (is_vooc_allow) {
		if (strcmp(cname, "WARM_SOC_VOTER") == 0 ||
		    strcmp(cname, "WARM_VOL_VOTER") == 0 ||
		    strcmp(cname, "WARM_FULL_VOTER") == 0) {
			stemp = atomic_read(&g_cached_shell_temp);
			safe_max = READ_ONCE(g_active_cfg.max_safe_temp);
			if (stemp < safe_max)
				regs->regs[2] = 0;
		}
		return 0;
	}

	if (is_vooc_disable) {
		if (strcmp(cname, "WARM_FULL_VOTER") == 0 ||
		    strcmp(cname, "SHELL_TEMP_VOTER") == 0) {
			stemp = atomic_read(&g_cached_shell_temp);
			safe_max = READ_ONCE(g_active_cfg.max_safe_temp);
			if (stemp < safe_max)
				regs->regs[2] = 0;
		}
		return 0;
	}

	if (is_cool_down) {
		if (led_on && strcmp(cname, "USER_VOTER") == 0) {
			stemp = atomic_read(&g_cached_shell_temp);
			safe_max = READ_ONCE(g_active_cfg.max_safe_temp);
			if (stemp < safe_max)
				regs->regs[2] = 0;
		}
		return 0;
	}

	if (led_on && strcmp(cname, "LED_ON_VOTER") == 0) {
		regs->regs[2] = 0;
	} else if (smart_chg &&
		   (strcmp(cname, "BCC_VOTER") == 0 ||
		    strcmp(cname, "SLOW_CHG_VOTER") == 0)) {
		regs->regs[2] = 0;
	}
	return 0;
}

static bool shell_kp_ok;

static int shell_temp_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	int t, soc, btemp, stop_s;

	t = (int)regs_return_value(regs);
	if (t > 0 && t <= 800)
		atomic_set(&g_cached_shell_temp, t);

	if (!READ_ONCE(enable) || !atomic_read(&g_psy_valid) || !atomic_read(&g_cached_charging))
		return 0;

	btemp = atomic_read(&g_cached_btemp);
	/* 无论当前壳温是否低于 38°C，均先更新过温冷却回差锁存状态 */
	if (t > 0 && t <= 750 && temp_cooldown_active(t, btemp))
		return 0;

	/* oplus_chglib_get_shell_temp 返回 0.1°C（如 433 = 43.3°C）；异常值/低温直接放行 */
	if (t <= 380 || t > 800)
		return 0;

	atomic_inc(&stat_calls);

	soc = atomic_read(&g_cached_soc);
	stop_s = READ_ONCE(g_active_cfg.stop_soc);

	if (stop_s < 100 && (soc >= stop_s || (READ_ONCE(sm_soc_latched) && soc > stop_s - 3)))
		return 0;

	regs->regs[0] = 380;
	atomic_inc(&stat_overrides);
	return 0;
}

static struct kretprobe shell_krp = {
	.kp.symbol_name = "oplus_chg_v2:oplus_chglib_get_shell_temp",
	.handler = shell_temp_ret,
	.maxactive = 16,
};

static bool register_shell_kretprobe(void)
{
	static const char * const cands[] = {
		"oplus_chg_v2:oplus_chglib_get_shell_temp",
		"oplus_chg:oplus_chglib_get_shell_temp",
		"oplus_chglib_get_shell_temp",
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(cands); i++) {
		shell_krp.kp.symbol_name = cands[i];
		shell_krp.kp.addr = NULL;
		shell_krp.kp.flags = 0;
		if (register_kretprobe(&shell_krp) == 0)
			return true;
	}
	return false;
}

static struct kprobe vote_kp = {
	.symbol_name = "oplus_chg_v2:vote",
	.pre_handler = vote_pre,
};

static bool register_vote_kprobe(void)
{
	static const char * const cands[] = {
		"oplus_chg_v2:vote",
		"oplus_chg:vote",
		"vote",
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(cands); i++) {
		vote_kp.symbol_name = cands[i];
		vote_kp.addr = NULL;
		vote_kp.flags = 0;
		if (register_kprobe(&vote_kp) == 0)
			return true;
	}
	return false;
}

static bool register_voocphy_kprobe(void)
{
	static const char * const cands[] = {
		"oplus_chg_v2:oplus_voocphy_set_fastchg_current",
		"oplus_chg:oplus_voocphy_set_fastchg_current",
		"oplus_voocphy_set_fastchg_current",
	};
	unsigned long fn;

	fn = lookup_sym_addr(cands, ARRAY_SIZE(cands));
	if (!fn)
		return false;
	if (!scan_voocphy_set_fastchg_current(fn, &g_voocphy))
		return false;
	voocphy_kp.symbol_name = NULL;
	voocphy_kp.addr = (kprobe_opcode_t *)fn;
	voocphy_kp.flags = 0;
	if (register_kprobe(&voocphy_kp) != 0)
		return false;
	pr_info("svooc_tune: voocphy_set_fastchg_current=%px (max=%#x ap=%#x full=%#x temp=%#x spec=%#x expect=%#x)\n",
		(void *)fn, g_voocphy.off_max, g_voocphy.off_ap, g_voocphy.off_full,
		g_voocphy.off_temp, g_voocphy.off_spec, g_voocphy.off_expect);
	return true;
}

static int __init svooc_tune_init(void)
{
	static const char * const cgcl_syms[] = {
		"oplus_chg_v2:cgcl_strategy_get_data",
		"oplus_chg:cgcl_strategy_get_data",
		"cgcl_strategy_get_data",
	};
	static const char * const puc2_syms[] = {
		"oplus_chg_v2:puc2_strategy_get_data",
		"oplus_chg:puc2_strategy_get_data",
		"puc2_strategy_get_data",
	};
	static const char * const puc_syms[] = {
		"oplus_chg_v2:puc_strategy_get_data",
		"oplus_chg:puc_strategy_get_data",
		"puc_strategy_get_data",
	};

	INIT_DELAYED_WORK(&psy_poll_dw, psy_poll_fn);

	if (resolve_strategy_get_data("cgcl_strategy_register",
				      cgcl_syms, ARRAY_SIZE(cgcl_syms),
				      &g_cgcl, false) == 0 &&
	    g_cgcl.gd_addr) {
		cgcl_krp.kp.addr = (kprobe_opcode_t *)g_cgcl.gd_addr;
		if (register_kretprobe(&cgcl_krp) == 0)
			kp_ok = true;
	}

	if ((resolve_strategy_get_data("puc2_strategy_register",
				       puc2_syms, ARRAY_SIZE(puc2_syms),
				       &g_puc, true) == 0 ||
	     resolve_strategy_get_data("puc_strategy_register",
				       puc_syms, ARRAY_SIZE(puc_syms),
				       &g_puc, true) == 0) &&
	    g_puc.gd_addr) {
		puc_krp.kp.addr = (kprobe_opcode_t *)g_puc.gd_addr;
		if (register_kretprobe(&puc_krp) == 0)
			puc_kp_ok = true;
	}

	if (register_voocphy_kprobe())
		voocphy_kp_ok = true;
	if (register_kretprobe(&tz_krp) == 0)
		tz_kp_ok = true;
	if (register_vote_kprobe())
		vote_kp_ok = true;
	if (register_shell_kretprobe())
		shell_kp_ok = true;

	if (!kp_ok && !puc_kp_ok && !voocphy_kp_ok && !vote_kp_ok && !shell_kp_ok) {
		if (tz_kp_ok) {
			unregister_kretprobe(&tz_krp);
			tz_kp_ok = false;
		}
		pr_err("svooc_tune: no compatible charging probes found\n");
		return -ENOENT;
	}

	if (READ_ONCE(enable))
		psy_poll_fn(NULL);
	pr_info("svooc_tune: ready (enable=%d, ap_max=%d, cgcl=%d, puc=%d, voocphy=%d, vote=%d, shell=%d, led=%d, smart=%d, full=%d)\n",
		enable ? 1 : 0, READ_ONCE(ap_max_temp),
		kp_ok ? 1 : 0, puc_kp_ok ? 1 : 0, voocphy_kp_ok ? 1 : 0,
		vote_kp_ok ? 1 : 0, shell_kp_ok ? 1 : 0,
		bypass_led_on ? 1 : 0, bypass_smart_chg ? 1 : 0,
		bypass_full_limit ? 1 : 0);
	return 0;
}

static void __exit svooc_tune_exit(void)
{
	atomic_set(&g_unloading, 1);
	WRITE_ONCE(enable, false);
	cancel_delayed_work_sync(&psy_poll_dw);
	if (voocphy_kp_ok) {
		unregister_kprobe(&voocphy_kp);
		voocphy_kp_ok = false;
	}
	if (shell_kp_ok) {
		unregister_kretprobe(&shell_krp);
		shell_kp_ok = false;
	}
	if (vote_kp_ok) {
		unregister_kprobe(&vote_kp);
		vote_kp_ok = false;
	}
	if (tz_kp_ok) {
		unregister_kretprobe(&tz_krp);
		tz_kp_ok = false;
	}
	if (puc_kp_ok) {
		unregister_kretprobe(&puc_krp);
		puc_kp_ok = false;
	}
	if (kp_ok) {
		unregister_kretprobe(&cgcl_krp);
		kp_ok = false;
	}
	cancel_delayed_work_sync(&psy_poll_dw);
	pr_info("svooc_tune: unloaded (calls=%d overrides=%d)\n",
		atomic_read(&stat_calls), atomic_read(&stat_overrides));
}

module_init(svooc_tune_init);
module_exit(svooc_tune_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Universal OPLUS SVOOC shell_temp probing ladder module");

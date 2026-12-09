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
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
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
/* CV 保护阈值改为相对本机满压动态计算 (get_vfull_mv() - 180) */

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
/* Init/exit ownership; a runtime canary trip only clears voocphy_kp_ok. */
static bool voocphy_registered;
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

	if (sd->bounds.ready || sd->rows_off < 0 || !kaddr_valid(ptr) || (ptr & 7))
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
	.hyst_temp = 10,
	.max_slope = 15,
	.max_safe_temp = 470,
	.batt_max_temp = 480,
	.cool_hyst = 10,
	.stop_soc = 80,
	.ctrl_mode = 1,
	.target_temp = 440,
	.pid_profile = 2,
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

static int hyst_temp = 10;
module_param(hyst_temp, int, 0644);
MODULE_PARM_DESC(hyst_temp, "temperature hysteresis in 0.1C before probing up (default 10 = 1.0C)");

static int max_slope = 15;
module_param(max_slope, int, 0644);
MODULE_PARM_DESC(max_slope, "max allowed shell_temp slope (0.1C/min) to probe up");

static int max_safe_temp = 470;
module_param(max_safe_temp, int, 0644);
MODULE_PARM_DESC(max_safe_temp, "fallback to stock when target temp >= max_safe_temp (0.1C, default 470)");

static int batt_max_temp = 480;
module_param(batt_max_temp, int, 0644);
MODULE_PARM_DESC(batt_max_temp, "fallback to stock when real batt_temp >= batt_max_temp (0.1C, default 480)");

static int cool_hyst = 10;
module_param(cool_hyst, int, 0644);
MODULE_PARM_DESC(cool_hyst, "cooldown hysteresis in 0.1C after hitting max_safe_temp/batt_max_temp (default 10 = 1.0C, 0 = off)");

static int stop_soc = 80;
module_param(stop_soc, int, 0644);
MODULE_PARM_DESC(stop_soc, "stop takeover when battery SOC >= stop_soc (1..100, default 80)");

static int ap_max_temp = 700;
module_param(ap_max_temp, int, 0644);
MODULE_PARM_DESC(ap_max_temp, "ap_ntc spoof ceiling in 0.1C (default 700 = 70.0C, 0 = disabled)");

static bool bypass_led_on = true;
module_param(bypass_led_on, bool, 0644);
MODULE_PARM_DESC(bypass_led_on, "ignore LED_ON_VOTER screen-on current throttling (default 1)");

static bool bypass_smart_chg = true;
module_param(bypass_smart_chg, bool, 0644);
MODULE_PARM_DESC(bypass_smart_chg, "ignore BCC_VOTER / SLOW_CHG_VOTER smart/night throttling (default 1)");

static bool bypass_full_limit = true;
module_param(bypass_full_limit, bool, 0644);
MODULE_PARM_DESC(bypass_full_limit, "conditionally relax voocphy full_limit when vbat < 4320mV and below redlines (default 1)");

/*
 * 原厂电压阶梯 (chip->off_max / fastchg_curv2) 向上放行。
 * 9a18ac0 曾彻底删除该路径以规避 68% 高内阻电芯 OVP，代价是阶梯一旦被 IR 压降
 * 打到低档便形成单向棘轮、永不自恢复（实测 52W -> 3.6A 后长时间锁死）。
 * 此处以三重门限 + 对称回落重建，默认关闭，需显式开启。
 */
static bool relax_cur_max;
module_param(relax_cur_max, bool, 0644);
MODULE_PARM_DESC(relax_cur_max, "allow raising stock voltage-ladder cur_max in low-SOC CC phase (default 0)");

static int relax_step = 5;
module_param(relax_step, int, 0644);
MODULE_PARM_DESC(relax_step, "max ladder relaxation per poll in 0.1A units (0..50, default 5 = 0.5A)");

static int relax_soc_max = 50;
module_param(relax_soc_max, int, 0644);
MODULE_PARM_DESC(relax_soc_max, "upper SOC bound for ladder relaxation in percent (default 50)");

static int relax_vmargin_mv = 100;
module_param(relax_vmargin_mv, int, 0644);
MODULE_PARM_DESC(relax_vmargin_mv, "stop relaxing when vbat exceeds vfull-this margin in mV (default 100, min 30)");

/*
 * 端电压刹车底流护栏（跨机型）：
 * 优先使用 hw_cap 的比例 (vbrake_floor_pct)，因为绝对 mA 值在不同功率档位
 * 机型上语义完全不同（2A 在 33W 机型上已近满载，在 100W 机型上形同虚设）。
 * vbrake_floor_ma > 0 时按绝对值处理，保留旧行为与手动覆盖能力。
 */
static int vbrake_floor_ma;
module_param(vbrake_floor_ma, int, 0644);
MODULE_PARM_DESC(vbrake_floor_ma, "absolute voltage-brake current floor in mA (0 = use vbrake_floor_pct, default 0)");

static int vbrake_floor_pct = 30;
module_param(vbrake_floor_pct, int, 0644);
MODULE_PARM_DESC(vbrake_floor_pct, "voltage-brake floor as percent of hw cap (default 30, 0 disables floor)");

/*
 * 四级电压刹车余量，单位 0.1%（相对满电截止电压），而非绝对 mV。
 * 跨机型：不同平台 FV(4.2/4.35/4.4/4.45V) 与电荷泵压降差异大，绝对阈值必然失配。
 * 默认值由 PKB110 实测反推并取整：100/130/160/250 mV over FV=4460mV
 *   -> 2.2% / 2.9% / 3.6% / 5.6%。
 * vbrake_p1 = 0 完全禁用电压刹车（fail-open，仍保留温度闭环）。
 */
static int vbrake_p1 = 22;
module_param(vbrake_p1, int, 0644);
MODULE_PARM_DESC(vbrake_p1, "voltage-brake band 1 in 0.1% of vfull (default 22 = 2.2%, 0 disables vbrake)");

static int vbrake_p2 = 29;
module_param(vbrake_p2, int, 0644);
MODULE_PARM_DESC(vbrake_p2, "voltage-brake band 2 in 0.1% of vfull (default 29)");

static int vbrake_p3 = 36;
module_param(vbrake_p3, int, 0644);
MODULE_PARM_DESC(vbrake_p3, "voltage-brake band 3 in 0.1% of vfull (default 36)");

static int vbrake_p4 = 56;
module_param(vbrake_p4, int, 0644);
MODULE_PARM_DESC(vbrake_p4, "voltage-brake band 4 in 0.1% of vfull (default 56)");

/*
 * 电压刹车的 SOC 门控：低于该值不启用。
 * CC 阶段大电流下带载端电压因 IR 压降虚高（实测 soc=20% 时 vbat 已达 4330，
 * 距 FV 4435 仅 105mV），此时用 vbat 比 FV 在物理上不成立，必然误判越线。
 * 刹车只应在 CV 转点之后、端电压真正代表电池荷电状态时介入。
 */
static int vbrake_soc_min = 55;
module_param(vbrake_soc_min, int, 0644);
MODULE_PARM_DESC(vbrake_soc_min, "only enable vbrake above this SOC percent (default 55, 0 = always)");

/*
 * IR 补偿：刹车前先把带载电压还原成电芯电压 v_cell = vbat - ibat*R。
 *
 * 为什么需要：带载端电压 = 电芯电压 + ibat*R，而 FV 是电芯侧的 CV 目标，
 * 两者直接比较必然随电流提前误判。实测本机 R≈10mOhm，4.35A 时虚高 44mV，
 * 导致 soc 66% 刚进 CV 就判越线并每拍 -300mA，而 OEM 此时仍在正常 2.4A 充电。
 * 内阻越大、电流越大，这个偏差越致命——高内阻电芯正是"频繁撞断崖"的机型。
 *
 * 默认关闭：多数平台的 OEM CV 曲线本身已含 IR 补偿，模块不需要独立判断；
 * 只有需要模块自行接管电压管理（如放开 relax_cur_max 提功率）时才打开。
 */
static bool ir_comp;
module_param(ir_comp, bool, 0644);
MODULE_PARM_DESC(ir_comp, "compensate IR drop (v_cell = vbat - ibat*mOhm/1000) before vbrake compare (default N)");

/* 电池包内阻 (mOhm)，仅在 ir_comp=1 时生效。典型锂电 5-20mOhm，高内阻老电芯可到 40+ */
static int ir_mohm = 10;
module_param(ir_mohm, int, 0644);
MODULE_PARM_DESC(ir_mohm, "pack internal resistance in mOhm for ir_comp (default 10, 1-80)");

/*
 * OEM 让位：原厂自己已经降流时，模块不再主动砍，只维持当前电流。
 *
 * 模块刹车与原厂 CV 曲线在做同一件事，叠加就是重复削减。实测本机 soc 58 起
 * cap 就从 3600 降到 3000（原厂 CV），模块此时再按 FV 门槛砍到 2400，功率
 * 从 22W 掉到 6-11W，而端电压根本没超。判据用 cap 相对本会话峰值跌幅（20%），
 * 是原厂的通用行为，不依赖任何机型常量。
 */
static bool vbrake_oem_yield = true;
module_param(vbrake_oem_yield, bool, 0644);
MODULE_PARM_DESC(vbrake_oem_yield, "yield vbrake to OEM once its cap drops 20% from session peak (default Y)");

/* 本会话观测到的 hw_cap 峰值 (0.1A)，用于判断原厂是否已自行降流；充电开始时清零 */
static atomic_t g_cap_peak_100 = ATOMIC_INIT(0);

/* 满电截止电压兜底 (mV)：0 = fail-open（三源都不可信时跳过电压刹车，绝不猜值） */
static int vfull_fallback_mv;
module_param(vfull_fallback_mv, int, 0644);
MODULE_PARM_DESC(vfull_fallback_mv, "last-resort vfull in mV when all sources are stale (0 = fail-open, skip vbrake)");

/* hw_cap 上限 (A)：0 = 自动（探测策略表 max_level，兜底 25A），非 0 强制覆盖 */
static int hw_cap_max_a;
module_param(hw_cap_max_a, int, 0644);
MODULE_PARM_DESC(hw_cap_max_a, "hard ceiling for hw cap in A (0 = auto from strategy max_level, fallback 25A)");

/* 阶梯状态快照：供 hw_raw 只读诊断，定位 cap 到底被谁按住的 */
static atomic_t g_ladder_cur_max = ATOMIC_INIT(0);  /* 本拍读到的原厂 cur_max */
static atomic_t g_ladder_stock = ATOMIC_INIT(0);    /* 原厂基准值（我们未接管时的值） */
static atomic_t g_ladder_ours = ATOMIC_INIT(0);     /* 我们上次写入的值，0 = 未接管 */
static atomic_t g_ladder_target = ATOMIC_INIT(0);   /* 本拍目标值 (0.1A) */
static atomic_t g_ladder_cap = ATOMIC_INIT(0);      /* 本拍 hw_cap (0.1A) */
static atomic_t g_ladder_full = ATOMIC_INIT(0);     /* full_limit 原始值 */
static atomic_t g_ladder_tempc = ATOMIC_INIT(0);    /* temp_curr 原始值 */
static atomic_t g_ladder_specc = ATOMIC_INIT(0);    /* spec_curr 原始值 */
static atomic_t stat_ladder_raise = ATOMIC_INIT(0);
static atomic_t stat_ladder_restore = ATOMIC_INIT(0);
static atomic_t stat_vbrake = ATOMIC_INIT(0);
static atomic_t stat_oem_yield = ATOMIC_INIT(0);

static int ctrl_mode = 1;
module_param(ctrl_mode, int, 0644);
MODULE_PARM_DESC(ctrl_mode, "0 = probing power-first mode, 1 = FAS thermal-first closed-loop control (default 1)");

static int target_temp = 440;
module_param(target_temp, int, 0644);
MODULE_PARM_DESC(target_temp, "closed-loop target steady temperature in 0.1C (350..470, default 440 = 44.0C)");

static int pid_profile = 2;
module_param(pid_profile, int, 0644);
MODULE_PARM_DESC(pid_profile, "closed-loop PID damping profile: 0=eco, 1=balanced, 2=turbo (default)");

static int proto_mode;
module_param(proto_mode, int, 0644);
MODULE_PARM_DESC(proto_mode, "0=stock, 1=disable UFCS, 2=SVOOC/VOOC only, 3=PPS/PD only, 4=UFCS only");

static bool debug_log = true;
module_param(debug_log, bool, 0644);
MODULE_PARM_DESC(debug_log, "enable rate-limited FAS diagnostic logs in dmesg (0=off, 1=on, default=1)");

static char cfg_curve[384] = "";
module_param_string(cfg_curve, cfg_curve, sizeof(cfg_curve), 0644);
MODULE_PARM_DESC(cfg_curve, "SVOOC curve: temp01:ma[:hyst01],... (empty = legacy cfg_steps)");

static char cfg_puc_curve[384] = "";
module_param_string(cfg_puc_curve, cfg_puc_curve, sizeof(cfg_puc_curve), 0644);
MODULE_PARM_DESC(cfg_puc_curve, "PPS curve: temp01:ma[:hyst01],... (empty = fallback cfg_ufcs_curve/cfg_curve)");

static char cfg_ufcs_curve[384] = "";
module_param_string(cfg_ufcs_curve, cfg_ufcs_curve, sizeof(cfg_ufcs_curve), 0644);
MODULE_PARM_DESC(cfg_ufcs_curve, "UFCS curve: temp01:ma[:hyst01],... (empty = fallback cfg_puc_curve/cfg_curve)");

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
static struct curve_tbl g_ufcs_curve;
static int vp_cur_idx = -1;
static int puc_cur_idx = -1;

enum puc_proto_kind {
	PUC_PROTO_NONE = 0,
	PUC_PROTO_PPS  = 1,
	PUC_PROTO_UFCS = 2,
};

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
static int g_pps_seen_max_ma;
static int g_ufcs_seen_max_ma;
static int g_puc_last_proto;
static atomic_t g_puc_proto = ATOMIC_INIT(PUC_PROTO_NONE);
static atomic_t g_cached_soc = ATOMIC_INIT(100);
static atomic_t g_cached_btemp = ATOMIC_INIT(480);
static atomic_t g_cached_vbat = ATOMIC_INIT(4500);
/*
 * 电池端满电截止电压的合法区间 (mV)。
 * 上限必须紧扣单节锂电的真实 CV 目标上限(4.4V/4.45V 平台 + 少量温补余量)，
 * 不能放到 4700：实测本机投票源会投出 4630，若上限 4700 则被当作合法值接受，
 * 而 4630 是带线损/CP 补偿的上层目标，不是电池端 CV——拿它去比 vbat 会把
 * 门槛整体抬高 195mV，刹车退化成只走最松的第四档，等于失效。
 * 下限 4100 用于挡住"临时降 CV"投出的 4141 这类偏低估。
 */
#define FV_SANE_MIN_MV 4100
#define FV_SANE_MAX_MV 4500

static atomic_t g_cached_fv_max_mv = ATOMIC_INIT(0);
static atomic64_t g_fv_max_ts_ns = ATOMIC64_INIT(0);
static atomic_t g_design_vfull_mv = ATOMIC_INIT(0);
static atomic64_t g_design_ts_ns = ATOMIC64_INIT(0);
/* 自校准：观测到的 OEM 断崖端电压（hw_cap 骤降瞬间的带载 vbat），跨机型不靠猜 */
static atomic_t g_cliff_vbat_mv = ATOMIC_INIT(0);
static atomic_t stat_cliff = ATOMIC_INIT(0);
static atomic_t g_vbat_valid = ATOMIC_INIT(0);
static atomic64_t g_vbat_ts_ns = ATOMIC64_INIT(0);
static atomic_t g_cached_shell_temp = ATOMIC_INIT(0);
static atomic64_t g_shell_ts_ns = ATOMIC64_INIT(0);
static atomic_t g_cached_ap_temp = ATOMIC_INIT(0);
static atomic64_t g_ap_ts_ns = ATOMIC64_INIT(0);
static atomic_t g_ap_tz_prio = ATOMIC_INIT(0);
static atomic_t g_fault_mask = ATOMIC_INIT(0);
#define FAULT_UNPLUG          BIT(0)
#define FAULT_SENSOR_MISSING  BIT(1)
#define FAULT_SENSOR_TIMEOUT  BIT(2)
#define FAULT_TEMP_COOLDOWN   BIT(3)
#define FAULT_AP_OVER_CEIL    BIT(4)
#define FAULT_STOP_SOC        BIT(5)
static atomic64_t g_btemp_ts_ns = ATOMIC64_INIT(0);
static atomic_t g_cached_ibat_ma = ATOMIC_INIT(0);

/*
 * 刹车比较用的电压：ir_comp 开启时把带载电压还原成电芯电压。
 * 关闭时直接返回带载电压（多数平台原厂 CV 已按带载口径补偿）。
 */
static int vcmp_cell_mv(int vbat_mv)
{
	int ib;

	if (!READ_ONCE(ir_comp))
		return vbat_mv;
	ib = atomic_read(&g_cached_ibat_ma);
	if (ib <= 0)
		return vbat_mv;
	return vbat_mv - (ib * clamp(READ_ONCE(ir_mohm), 1, 80)) / 1000;
}
static atomic_t g_cached_ibus_ma = ATOMIC_INIT(0);
static atomic_t g_cached_pwr_mw = ATOMIC_INIT(0);
static atomic_t g_is_dual_cell = ATOMIC_INIT(0);
static atomic_t g_cached_charging = ATOMIC_INIT(0);
static atomic_t g_psy_valid = ATOMIC_INIT(0);
static atomic_t g_safe_bypass = ATOMIC_INIT(1);
static atomic_t sm_stemp_latched = ATOMIC_INIT(0);
static atomic_t sm_btemp_latched = ATOMIC_INIT(0);
static atomic_t stat_calls = ATOMIC_INIT(0);
static atomic_t stat_overrides = ATOMIC_INIT(0);

/* 三通道独立 8 点前后半窗均值差分观察器（按真实采样时间戳归一化，兼容任意 Hook 节拍，纯整数） */
#define TEMP_WIN_SIZE 8
#define TEMP_WIN_MAX_GAP_NS 30000000000ULL /* 超过 30s 断档自动重置窗口防陈旧拼接 */
struct thermal_chan {
	int hist[TEMP_WIN_SIZE];   /* 历史真实温度 (0.1°C) */
	u64 ts_ns[TEMP_WIN_SIZE];  /* 对应采样时间戳 (ns) */
	u64 last_ts_ns;
	u8  idx;
	u8  count;
	int slope_d10_per_min;     /* 温升斜率 (0.1°C/min) */
};

enum limit_reason_t {
	LIMIT_NONE = 0,
	LIMIT_SHELL_CTRL,  /* 壳温回路主导限流 */
	LIMIT_BATT_CTRL,   /* 电芯温度回路主导限流 */
	LIMIT_AP_GUARD,    /* AP 主板过热软护栏锁升 */
	LIMIT_EXT_HEAT,    /* 外部热源(游戏)或散热恶化锁升 */
	LIMIT_OEM_CV,      /* 高压恒压段交还原厂 CV 阶梯 */
	LIMIT_SAFE_BYPASS, /* 触及硬红线或传感器异常，全 Hook 旁路 */
};

enum ext_heat_t {
	EXT_HEAT_NONE = 0,
	EXT_HEAT_SOC  = 1, /* SoC 大型游戏等外部热源 */
	EXT_HEAT_ENV  = 2, /* 厚壳/被窝等散热恶化 */
};

static struct thermal_chan ch_shell;
static struct thermal_chan ch_batt;
static struct thermal_chan ch_ap;
static u64 fas_last_tick_ns;
static u64 fas_last_step_ns;       /* 上次改档时间（用于升流驻留防抖 min_dwell） */
static u64 fas_ieq_freeze_until_ns;/* 主动降流 >=200mA 后冻结 ieq 学习 18s */
static u64 fas_last_ieq_ns;        /* ieq 每 6s 最多慢修一次 */
static u64 fas_last_dbg_ns;        /* debug_log 限速时间戳（每 6s 最多一条） */
static int fas_last_delta;         /* 最近一次 FAS 步进量 (mA) */
static int fas_last_hw_cap_ma;     /* 最近一次硬件上限 (mA) */
static int fas_out_ma;             /* 当前输出电流 (mA, 800..12000) */
static int fas_pre_dip_ma;         /* 记录因 hw_cap 瞬时回落被压低前的温控目标，用于低温区快速恢复 */
static int fas_ieq_ma;             /* 三门控辨识的稳态热平衡电流 (mA) */
static int fas_slope;              /* 当前主导温升斜率 (0.1°C/min) */
static int fas_ext_heat;           /* enum ext_heat_t: 0/1/2 */
static int fas_limit_reason;       /* enum limit_reason_t */
static int g_unplug_ticks;         /* 连续非充电计数（防 SVOOC 握手切换 1 拍抖动） */
static int g_bypass_clear_ticks;   /* 红线解除需连续稳定 3 周期防抖 */
static bool g_had_hard_fault;      /* 标记是否经历过硬故障旁路（防止重置 fas_out_ma 后跳过 3 周期防抖） */

/* 动态获取本机单节等效满电截止电压 (mV)，返回 0 表示不可信（调用方须 fail-open）
 * 三源合成: FV_MAX 投票值(须 120s 内新鲜) / VOLTAGE_MAX_DESIGN|VOLTAGE_MAX / 可选兜底。
 *
 * 为什么必须做合成而不是直接取投票值:
 * FV_MAX 投票钩子是"最后投票者胜出"写入, 而原厂 votable 本身按 MAX 聚合。低电量/
 * 温补阶段的临时降 CV 投票会永久污染缓存(实测本机 effective=4460 却被写成 4141,
 * 且不再刷新, 因为投票只在数值变化时才发生)。参考值压低 319mV 后四级刹车门槛整体
 * 下移, 端电压 4060 即判定越线, 每拍 -300 把电流压到 1300mA 底线(9W)形成死锁。
 * 故: 投票值只在与 design 取大时参与, 且必须新鲜。
 *
 * 但 design 也未必可信: 部分平台把 VOLTAGE_MAX(_DESIGN) 实现为 voltage_now 的别名
 * (实测 PKB110: 两者同为 4319, voltage_max_design 读空), 采到的其实是当前端电压。
 * 因此 design 样本在采集侧要求比端电压高出 30mV, 否则丢弃; 且带 120s 新鲜度,
 * 脏值最多存活一个周期。三源全废时返回 0, 由调用方 fail-open 跳过刹车。
 */
static int get_vfull_mv(void)
{
	int fv = atomic_read(&g_cached_fv_max_mv);
	int dv = atomic_read(&g_design_vfull_mv);
	u64 now = ktime_get_boottime_ns();
	u64 dts = (u64)atomic64_read(&g_design_ts_ns);
	/*
	 * fv 不做时间过期：FV_MAX 是设备的静态属性，而投票只在数值变化时才写入，
	 * 数值一旦稳定就再也不刷新时间戳。实测 4435 稳定后 120s 即被判过期，
	 * vfull 归 0 导致刹车整块 fail-open（参数开着、参考值也对，却完全不动作）。
	 * 脏值防护由两侧共同承担：
	 *   向下污染（临时降 CV，实测把 4460 写成 4141）→ 写入侧单调取大挡住；
	 *   向上污染（上层补偿目标，实测投出 4630）→ FV_SANE_MAX_MV 区间挡住。
	 */
	bool fv_ok = (fv >= FV_SANE_MIN_MV && fv <= FV_SANE_MAX_MV);
	/* design 同样要求新鲜：被拒的脏样本不会刷新时间戳，最多存活 120s 自动过期 */
	bool dv_ok = (dv >= FV_SANE_MIN_MV && dv <= FV_SANE_MAX_MV && dts != 0 && now >= dts &&
		      (now - dts) < 120000000000ULL);

	if (fv_ok && dv_ok)
		return max(fv, dv);
	if (fv_ok)
		return fv;
	if (dv_ok)
		return dv;
	/*
	 * 三源全部不可信：默认返回 0 = fail-open，由调用方跳过电压刹车。
	 * 绝不在此猜一个常数（旧版硬编码 4480mV）——跨机型猜错的后果不是少一层
	 * 保护，而是参考值污染：四级门槛整体平移，端电压一动就判越线，形成死锁。
	 * 只有用户显式设置 vfull_fallback_mv 时才使用固定值。
	 */
	{
		int fb = READ_ONCE(vfull_fallback_mv);

		return (fb >= 3000 && fb <= 5000) ? fb : 0;
	}
}

/* 刹车余量换算：0.1% 相对 FV -> 等效 mV，夹紧到 [20, 1000] 防噪声误触与比例失真 */
static int vfull_band_mv(int v_full, int pct_d10)
{
	int mv;

	if (v_full <= 0 || pct_d10 <= 0)
		return 0;
	mv = (v_full * pct_d10) / 1000;
	return clamp(mv, 20, 1000);
}

/* hw_cap 上限（0.1A 单位）：参数覆盖 > 策略表探测值 > 25A 兜底。不写死 12A，避免高功率机型被截断 */
static int hw_cap_ceiling_100(void)
{
	int a = READ_ONCE(hw_cap_max_a);

	if (a > 0)
		return clamp(a * 10, 20, 500);
	if (g_cgcl.bounds.ready && g_cgcl.bounds.max_level >= 20)
		return clamp(g_cgcl.bounds.max_level, 20, 500);
	return 250;
}


/* 读取 15s 内新鲜的拟合壳温，超时返回 0（自动回退为电芯单回路，避免陈旧壳温误导） */
static int get_fresh_shell_temp(u64 now_ns)
{
	int st = atomic_read(&g_cached_shell_temp);
	u64 ts = (u64)atomic64_read(&g_shell_ts_ns);

	if (st <= 0 || st > 750 || ts == 0 || now_ns < ts ||
	    (now_ns - ts) >= 15000000000ULL)
		return 0;
	return st;
}

static void thermal_chan_reset(struct thermal_chan *ch)
{
	ch->idx = 0;
	ch->count = 0;
	ch->last_ts_ns = 0;
	ch->slope_d10_per_min = 0;
}

static void thermal_chan_push(struct thermal_chan *ch, int real_temp_d10, u64 now_ns)
{
	int old_sum = 0, new_sum = 0;
	u64 t0, old_rel = 0, new_rel = 0, dt_ms;
	s64 slope_raw;
	int i, pos;

	/* 若采样间隔断档超过 30s（如长时间休眠或旁路），重置窗口避免陈旧温度拼接 */
	if (ch->count > 0 && ch->last_ts_ns != 0 &&
	    (now_ns < ch->last_ts_ns || (now_ns - ch->last_ts_ns) > TEMP_WIN_MAX_GAP_NS))
		thermal_chan_reset(ch);

	ch->hist[ch->idx] = real_temp_d10;
	ch->ts_ns[ch->idx] = now_ns;
	ch->last_ts_ns = now_ns;
	ch->idx = (ch->idx + 1) % TEMP_WIN_SIZE;
	if (ch->count < TEMP_WIN_SIZE) {
		ch->count++;
		ch->slope_d10_per_min = 0;
		return;
	}
	t0 = ch->ts_ns[ch->idx]; /* 窗口内最早采样点 */
	for (i = 0; i < TEMP_WIN_SIZE; i++) {
		u64 rel;

		pos = (ch->idx + i) % TEMP_WIN_SIZE;
		rel = (ch->ts_ns[pos] >= t0) ? (ch->ts_ns[pos] - t0) : 0;
		if (i < 4) {
			old_sum += ch->hist[pos];
			old_rel += rel;
		} else {
			new_sum += ch->hist[pos];
			new_rel += rel;
		}
	}
	if (new_rel <= old_rel) {
		ch->slope_d10_per_min = 0;
		return;
	}
	/* 前后半窗时间中心距 dt_ms = ((new_rel - old_rel) / 4) / 1e6 */
	dt_ms = (new_rel - old_rel) / 4000000ULL;
	if (dt_ms < 1000 || dt_ms > 120000) {
		ch->slope_d10_per_min = 0;
		return;
	}
	/* 分钟斜率 = ((new_sum - old_sum)/4) * (60000 / dt_ms) = (new_sum - old_sum) * 15000 / dt_ms */
	slope_raw = div_s64((s64)(new_sum - old_sum) * 15000LL, (s64)dt_ms);
	ch->slope_d10_per_min = clamp_t(int, (int)slope_raw, -100, 150);
}

static void fas_reset_locked(void)
{
	thermal_chan_reset(&ch_shell);
	thermal_chan_reset(&ch_batt);
	thermal_chan_reset(&ch_ap);
	fas_last_tick_ns = 0;
	fas_last_step_ns = 0;
	fas_ieq_freeze_until_ns = 0;
	fas_last_ieq_ns = 0;
	fas_out_ma = 0;
	fas_pre_dip_ma = 0;
	fas_ieq_ma = 0;
	fas_slope = 0;
	fas_ext_heat = EXT_HEAT_NONE;
	fas_limit_reason = LIMIT_NONE;
	fas_last_delta = 0;
	fas_last_hw_cap_ma = 0;
}

/* 单通道 12s 前瞻预测与增量式非对称步进计算 */
static int calc_chan_delta_ma(int real_temp, int slope_min, int target_temp,
			      int kp_down, int kp_up, int max_drop,
			      int max_rise_warm, int max_rise_cold, bool cold_zone)
{
	int t_pred = real_temp + (slope_min / 5);
	int err = target_temp - t_pred;

	/* ±0.2°C 稳态控制死区：消灭量化微跳导致的频繁切档 */
	if (err >= -2 && err <= 2 && slope_min >= -2 && slope_min <= 2)
		return 0;

	if (err < 0) {
		int drop = (err * kp_down) / 10;

		/* 按 100mA 步进对齐，与升流及 100mA 返回口径一致，消除累积截断偏移 */
		drop = ((drop - 50) / 100) * 100;
		if (drop > -100)
			drop = -100;
		if (drop < max_drop)
			drop = max_drop;
		return drop;
	} else {
		int rise = (err * kp_up) / 10;
		int max_rise = cold_zone ? max_rise_cold : max_rise_warm;

		if (rise < 100)
			return 0;
		if (rise > max_rise)
			rise = max_rise;
		return (rise / 100) * 100;
	}
}

/*
 * 双回路 Min-Select 非对称闭环 + 三门控热平衡学习 + 升流驻留防抖（调用方已持有 tune_lock）
 */
static int fas_step_locked(u64 now_ns, int raw_stemp, int btemp,
			   int cur_max_100, int hw_cap_100)
{
	bool has_shell = (raw_stemp > 0 && raw_stemp <= 750);
	bool ap_fresh = false;
	int tgt_batt, ap_t = 0, ap_ceil;
	int kp_dn, kp_up, max_drop, max_rise_warm, max_rise_cold, floor_ma, prof;
	int d_batt = 0, delta = 0;
	int dom_temp, dom_tgt, dom_slope, hw_cap_ma;
	int prev_ext = fas_ext_heat;
	int pwr_w, ibat_ma, ibus_est, vbat;
	u64 ap_ts, dwell_ns, warm_dwell_ns;
	bool cold_zone, ap_guard = false;

	hw_cap_ma = clamp(hw_cap_100, 5, hw_cap_ceiling_100()) * 100;
	if (fas_out_ma <= 0) {
		int ieq_lo = min(2200, hw_cap_ma);

		/* 直接以 100% DTBO 硬件阶梯上限起步，仅在逼近电池/主板目标温区时由 FAS 平滑收流 */
		fas_out_ma = hw_cap_ma;
		fas_ieq_ma = clamp((hw_cap_ma * 65) / 100, ieq_lo, hw_cap_ma);
		fas_last_tick_ns = now_ns;
		fas_last_step_ns = now_ns;
		return clamp((fas_out_ma + 50) / 100, min(8, hw_cap_100), hw_cap_100);
	}

	/* 固定 2s 主 tick */
	if (fas_last_tick_ns != 0 && now_ns >= fas_last_tick_ns &&
	    (now_ns - fas_last_tick_ns) < 2000000000ULL) {
		if (fas_out_ma > hw_cap_ma) {
			if (fas_out_ma > fas_pre_dip_ma)
				fas_pre_dip_ma = fas_out_ma;
			fas_out_ma = hw_cap_ma;
		}
		return clamp((fas_out_ma + 50) / 100, min(8, hw_cap_100), hw_cap_100);
	}
	fas_last_tick_ns = now_ns;

	/* 1. 三通道独立入环与独立求导（按真实时间戳归一化，消除被动回调间隔漂移导致的斜率失真） */
	thermal_chan_push(&ch_batt, btemp, now_ns);
	if (has_shell)
		thermal_chan_push(&ch_shell, raw_stemp, now_ns);

	ap_ceil = READ_ONCE(ap_max_temp);
	ap_t = atomic_read(&g_cached_ap_temp);
	ap_ts = (u64)atomic64_read(&g_ap_ts_ns);
	if (ap_t > 100 && ap_t <= 1050 &&
	    ap_ts != 0 && now_ns >= ap_ts && (now_ns - ap_ts) < 10000000000ULL) {
		ap_fresh = true;
		thermal_chan_push(&ch_ap, ap_t, now_ns);
	}

	/* 2. 仅以电池目标温度 (+ 主板 AP 护栏) 作为闭环主控目标，不因壳温提前降流 */
	tgt_batt = clamp(g_active_cfg.target_temp, 350, 470);
	if (tgt_batt > g_active_cfg.batt_max_temp - 10)
		tgt_batt = g_active_cfg.batt_max_temp - 10;

	/* 3. 双条件热梯度外热判定（仅关注电芯与 AP 主板；EXT_HEAT_ENV 仅在逼近电芯目标 0.5°C 内触发） */
	pwr_w = atomic_read(&g_cached_pwr_mw) / 1000;
	if (ap_fresh && (ap_t - btemp) >= 100 && ap_t >= 520 && ch_ap.slope_d10_per_min >= 6) {
		fas_ext_heat = EXT_HEAT_SOC;
	} else if (pwr_w >= 15 &&
		   btemp >= tgt_batt - 5 &&
		   ch_batt.slope_d10_per_min >= 8 &&
		   (!ap_fresh || ch_ap.slope_d10_per_min <= 4)) {
		fas_ext_heat = EXT_HEAT_ENV;
	} else if (fas_ext_heat != EXT_HEAT_NONE &&
		   ((ch_batt.slope_d10_per_min <= 3 &&
		     (!ap_fresh || ch_ap.slope_d10_per_min <= 3)) ||
		    /* 温度已回落到进入阈值 (tgt-5) 以下 3°C 以上：说明外热已不存在，
		     * 此时若仍要求斜率<=3 才能解锁，会在电流被压死、温升停滞的状态下永久锁死 */
		    btemp < tgt_batt - 8)) {
		fas_ext_heat = EXT_HEAT_NONE;
	}

	prof = clamp(g_active_cfg.pid_profile, 0, 2);
	/* 按本机 hw_cap_ma 自适应冷启动步长（约 5% 硬件上限/拍，对齐 100mA，范围 200..500mA） */
	max_rise_cold = clamp_t(int, ((hw_cap_ma / 20) / 100) * 100, 200, 500);
	if (prof == 0) {
		kp_dn = 180; kp_up = 100; max_drop = -300;
		max_rise_warm = 100; max_rise_cold = min_t(int, max_rise_cold, 200);
		floor_ma = 1200; warm_dwell_ns = 6000000000ULL;
	} else if (prof == 2) {
		kp_dn = 120; kp_up = 180; max_drop = -200;
		max_rise_warm = clamp_t(int, ((hw_cap_ma / 25) / 100) * 100, 200, 300);
		floor_ma = 2200; warm_dwell_ns = 4000000000ULL;
	} else {
		kp_dn = 140; kp_up = 140; max_drop = -300;
		max_rise_warm = 200; max_rise_cold = min_t(int, max_rise_cold, 300);
		floor_ma = 1800; warm_dwell_ns = 4000000000ULL;
	}

	cold_zone = ((tgt_batt - btemp) >= 20);

	/* 4. 电芯温度闭环控制（低温区紧贴满额 DTBO 阶梯） */
	d_batt = calc_chan_delta_ma(btemp, ch_batt.slope_d10_per_min, tgt_batt,
				    kp_dn, kp_up, max_drop, max_rise_warm, max_rise_cold, cold_zone);
	delta = d_batt;
	dom_temp = btemp;
	dom_tgt = tgt_batt;
	dom_slope = ch_batt.slope_d10_per_min;
	fas_limit_reason = (delta < 0) ? LIMIT_BATT_CTRL : LIMIT_NONE;
	fas_slope = dom_slope;

	/* 兼容 33W/45W 小功率机型：常规区保底不超过硬件上限的 35%（最低 800mA）；超目标 +1.5°C 允许直接下探至 800mA */
	{
		int cap_floor = max_t(int, 800, ((hw_cap_ma * 35) / 10000) * 100);
		if (floor_ma > cap_floor)
			floor_ma = cap_floor;
	}
	if (dom_temp >= dom_tgt + 15)
		floor_ma = 800;
	if (floor_ma > hw_cap_ma)
		floor_ma = hw_cap_ma;

	/* 5. 三门控 fas_ieq_ma 稳态平衡电流学习（目标温区 + 18s 热惯性冷却 + 2:1/1:1 口径有效负载门控） */
	vbat = atomic_read(&g_cached_vbat);
	ibat_ma = atomic_read(&g_cached_ibat_ma);
	ibus_est = atomic_read(&g_cached_ibus_ma);
	if (ibus_est < 100)
		ibus_est = atomic_read(&g_is_dual_cell) ? ibat_ma : (ibat_ma / 2);
	if (dom_temp >= dom_tgt - 15 && dom_temp <= dom_tgt + 10 &&
	    now_ns >= fas_ieq_freeze_until_ns &&
	    vbat < get_vfull_mv() &&
	    ibus_est >= 500 &&
	    abs(ibus_est - fas_out_ma) <= 800 &&
	    (fas_last_ieq_ns == 0 || now_ns - fas_last_ieq_ns >= 6000000000ULL)) {
		int ieq_step = clamp(-dom_slope * 15, -100, 100);

		if (ieq_step == 0 && fas_out_ma != fas_ieq_ma)
			ieq_step = clamp(fas_out_ma - fas_ieq_ma, -100, 100);
		fas_ieq_ma = clamp(fas_ieq_ma + ieq_step, 800, hw_cap_ma);
		fas_last_ieq_ns = now_ns;
	}

	/* 若主导温度已回落至目标 -0.5°C 以下且壳温/电芯均已企稳降温，提前解除外热锁存 */
	if (fas_ext_heat != EXT_HEAT_NONE &&
	    dom_temp <= dom_tgt - 5 &&
	    ch_batt.slope_d10_per_min <= 2)
		fas_ext_heat = EXT_HEAT_NONE;

	/* 6. AP 软护栏与外热锁升（外热仅限制 2500mA 以上或贴近目标的激进升流，不卡死常规边玩边充） */
	if (ap_fresh && ap_ceil > 0 && ap_t >= ap_ceil - 20)
		ap_guard = true;
	if (delta > 0 && ap_guard) {
		delta = 0;
		fas_limit_reason = LIMIT_AP_GUARD;
	} else if (delta > 0 && fas_ext_heat != EXT_HEAT_NONE) {
		if (fas_out_ma >= 2500 || dom_temp >= dom_tgt - 3) {
			delta = 0;
			fas_limit_reason = LIMIT_EXT_HEAT;
		} else if (delta > 100) {
			delta = 100;
		}
	}

	/* 6b. 端电压余量刹车（跨机型：余量按 FV 百分比缩放，而非绝对 mV）
	 * 实测 PKB110 80W: 模块把端电压推到 FV_MAX-90mV 时 OEM 立即硬砍到 2W,
	 * 形成 0<->44W 极限环。四级回落让电流在撞上 OEM 断崖之前先自己退下来,
	 * 用可控的小幅降流换取功率连续性, 平均功率反而更高。
	 * 注意: 此处 vbat 是带载端电压(含 IR 压降), 刹车本质是 IR 感知的电流上限。
	 *
	 * 跨机型三点:
	 * 1. 余量 = FV * pct (vbrake_p*)，绝对 mV 会随 FV/压降差异整体失配；
	 * 2. vfull 不可信时整块 fail-open，绝不猜常数；
	 * 3. 若已观测到本机 OEM 断崖 (g_cliff_vbat_mv)，第一档提前收窄到断崖下方，
	 *    该点是本机实测而非机型常量，换机后自动重新学习。
	 */
	if (vbat > 2500 && atomic_read(&g_vbat_valid)) {
		int v_full = get_vfull_mv();
		bool vb = false;
		/*
		 * 比较用的电压。ir_comp 开启时去掉 IR 压降还原成电芯电压；
		 * 关闭时沿用带载电压（原厂已做补偿的平台上更贴近其判断口径）。
		 */
		bool ir_on = READ_ONCE(ir_comp);
		int vcmp = vcmp_cell_mv(vbat);

		if (v_full > 0 && READ_ONCE(vbrake_p1) > 0 &&
		    atomic_read(&g_cached_soc) >= clamp(READ_ONCE(vbrake_soc_min), 0, 100)) {
			int b1 = vfull_band_mv(v_full, READ_ONCE(vbrake_p1));
			int b2 = vfull_band_mv(v_full, READ_ONCE(vbrake_p2));
			int b3 = vfull_band_mv(v_full, READ_ONCE(vbrake_p3));
			int b4 = vfull_band_mv(v_full, READ_ONCE(vbrake_p4));
			int cliff = atomic_read(&g_cliff_vbat_mv);

			/* 强制单调：用户把比例改成非单调时，低档位不至于被高档位遮蔽 */
			b2 = max(b2, b1);
			b3 = max(b3, b2);
			b4 = max(b4, b3);

			/*
			 * 自校准收窄：断崖下方留 20mV。
			 * ir_comp 开启时跳过——IR 补偿已经从物理上给出了电芯电压，
			 * cliff 是基于带载电压的启发式，两者叠加会重复收窄。
			 * 区间取 [20, b4]：收窄方向就是"更早介入"，不能被 clamp 抬回 b1
			 * （旧写法 clamp(cm, b1, b4) 在 cm<b1 时返回 b1，等于自校准从未生效）。
			 */
			if (!ir_on && cliff > 3000 && cliff < v_full) {
				int cm = v_full - cliff + 20;

				b1 = clamp(cm, 20, b4);
			}

			if (vcmp >= v_full - b1) {
				if (delta > -300)
					delta = -300;
				fas_limit_reason = LIMIT_OEM_CV;
				atomic_inc(&stat_vbrake);
				vb = true;
			} else if (vcmp >= v_full - b2) {
				if (delta > -200)
					delta = -200;
				if (fas_limit_reason == LIMIT_NONE)
					fas_limit_reason = LIMIT_OEM_CV;
				atomic_inc(&stat_vbrake);
				vb = true;
			} else if (vcmp >= v_full - b3 && delta > 0) {
				delta = 0;
				if (fas_limit_reason == LIMIT_NONE)
					fas_limit_reason = LIMIT_OEM_CV;
				atomic_inc(&stat_vbrake);
				vb = true;
			} else if (vcmp >= v_full - b4 && delta > 100) {
				delta = 100;
				atomic_inc(&stat_vbrake);
				vb = true;
			}
		}

		/*
		 * OEM 让位：原厂 cap 已从本会话峰值跌 20% 以上，说明它在按自己的
		 * CV 曲线降流，模块再叠加就是重复削减——实测端电压未超而功率从
		 * 22W 被压到 6-11W。让位后只维持当前目标，既不砍也不加。
		 */
		if (vb && READ_ONCE(vbrake_oem_yield)) {
			int peak = atomic_read(&g_cap_peak_100);

			if (peak > 0 && hw_cap_100 * 100 < peak * 80) {
				delta = 0;
				atomic_inc(&stat_oem_yield);
				vb = false;
			}
		}

		/* 底流护栏：刹车允许降流，但绝不把目标压到地板以下。
		 * 实测脏参考值(4141 vs 真实 4460)下, 刹车每拍 -300 一路顶到 1300mA
		 * 底线(9W) 且 OEM 允许的 cap=3800 被完全浪费, 形成比振荡更差的死锁。
		 * 此处只约束"刹车生效时"的行为: 到护栏仅禁止继续加流, 不强制降流。
		 * 地板默认取 hw_cap 的 30%（跨机型），vbrake_floor_ma>0 时才用绝对值。 */
		if (vb) {
			int fpct = clamp(READ_ONCE(vbrake_floor_pct), 0, 95);
			int fab = READ_ONCE(vbrake_floor_ma);
			int vfloor;

			if (fab > 0)
				vfloor = fab;
			else if (fpct > 0)
				vfloor = (hw_cap_ma * fpct) / 100;
			else
				vfloor = 0;
			vfloor = min(vfloor, hw_cap_ma);
			if (vfloor < 0)
				vfloor = 0;
			if (fas_out_ma <= vfloor) {
				if (delta > 0)
					delta = 0;
			} else if (delta < vfloor - fas_out_ma) {
				delta = vfloor - fas_out_ma;
			}
		}
	}

	/* 7. 中温软着陆锚定（仅在距目标 1.0°C 内且温升 >= 0.7°C/min 时启用，避免 42°C 附近过早锁死爬坡） */
	if (!cold_zone && dom_temp >= dom_tgt - 10 && delta > 0 && fas_ieq_ma >= 800 &&
	    fas_last_ieq_ns != 0 && now_ns >= fas_last_ieq_ns &&
	    (now_ns - fas_last_ieq_ns) < 60000000000ULL &&
	    fas_out_ma >= fas_ieq_ma + 600 && dom_slope >= 7) {
		delta = 0;
	}

	/* 8. hw_cap 瞬时回落后在低温区快速追平 + 升流驻留防抖（min_dwell） */
	if (delta < 0) {
		fas_pre_dip_ma = 0; /* 温控主动降流时清除回落记忆 */
		fas_out_ma = clamp(fas_out_ma + delta, floor_ma, hw_cap_ma);
		fas_last_step_ns = now_ns;
		if (delta <= -200)
			fas_ieq_freeze_until_ns = now_ns + 18000000000ULL;
	} else {
		if (fas_out_ma > hw_cap_ma) {
			if (fas_out_ma > fas_pre_dip_ma)
				fas_pre_dip_ma = fas_out_ma;
			fas_out_ma = hw_cap_ma;
		} else if (cold_zone && fas_ext_heat == EXT_HEAT_NONE && !ap_guard && hw_cap_ma > fas_out_ma) {
			/* 低温区且主板安全时直接跑满当前 DTBO 阶梯上限 */
			fas_out_ma = hw_cap_ma;
			fas_last_step_ns = now_ns;
			fas_pre_dip_ma = 0;
		}
		if (delta > 0) {
			dwell_ns = cold_zone ? 2000000000ULL : warm_dwell_ns;
			if (fas_last_step_ns == 0 || now_ns - fas_last_step_ns >= dwell_ns) {
				fas_out_ma = clamp(fas_out_ma + delta, floor_ma, hw_cap_ma);
				fas_last_step_ns = now_ns;
			}
		} else if (fas_out_ma < floor_ma) {
			fas_out_ma = floor_ma;
		}
	}

	if (cur_max_100 > 0 && cur_max_100 == hw_cap_100 && fas_out_ma >= hw_cap_ma &&
	    fas_limit_reason == LIMIT_NONE)
		fas_limit_reason = LIMIT_OEM_CV;

	/*
	 * 自校准 OEM 断崖：hw_cap 相对上一拍骤降 45% 以上，且端电压处在满电附近，
	 * 判定为撞上 OEM 的过压/CV 断崖，记录当时的带载 vbat。
	 * 换机型无需任何常量：本机自己撞一次就学到拐点，供第一档刹车提前收窄。
	 * 下界 vfull-400mV 用于排除低电量与温度导致的正常降档。
	 */
	if (fas_last_hw_cap_ma > 0 && hw_cap_ma > 0 &&
	    hw_cap_ma * 100 < fas_last_hw_cap_ma * 55 && vbat > 2500) {
		int vf = get_vfull_mv();

		if (vf > 0 && vbat < vf && vbat > vf - 400) {
			int old = atomic_read(&g_cliff_vbat_mv);

			if (old == 0 || vbat > old)
				atomic_set(&g_cliff_vbat_mv, vbat);
			atomic_inc(&stat_cliff);
		}
	}

	fas_last_delta = delta;
	fas_last_hw_cap_ma = hw_cap_ma;
	if (fas_ext_heat != prev_ext)
		fas_last_dbg_ns = 0; /* 外热状态切换时允许调用方锁外立即打印一次日志 */

	return clamp((fas_out_ma + 50) / 100, min(8, hw_cap_100), hw_cap_100);
}

static void fas_maybe_log_unlocked(const char *tag, u64 now_ns, int st, int bt,
				   int out_ma, int ieq_ma, int delta, int hw_cap_ma,
				   int sb, int ss, int sa, int ext, int limit,
				   bool force_log)
{
	static atomic64_t last_log_ns = ATOMIC64_INIT(0);
	u64 prev;

	if (!force_log && !READ_ONCE(debug_log))
		return;
	prev = (u64)atomic64_read(&last_log_ns);
	if (!force_log && prev != 0 && now_ns >= prev && (now_ns - prev) < 6000000000ULL)
		return;
	atomic64_set(&last_log_ns, (s64)now_ns);
	pr_info("svooc_tune: [%s] st=%d bt=%d ap=%d(p%d) slope=%d/%d/%d pwr=%dW vbat=%d/%d ibat=%d dual=%d ext=%d lim=%d d=%d out=%d ieq=%d cap=%d\n",
		tag, st, bt, atomic_read(&g_cached_ap_temp), atomic_read(&g_ap_tz_prio),
		sb, ss, sa, atomic_read(&g_cached_pwr_mw) / 1000,
		atomic_read(&g_cached_vbat), get_vfull_mv(), atomic_read(&g_cached_ibat_ma),
		atomic_read(&g_is_dual_cell), ext, limit, delta, out_ma, ieq_ma, hw_cap_ma);
}

static struct delayed_work psy_poll_dw;
/* The worker never takes this mutex: stop waits for the worker under it. */
static DEFINE_MUTEX(psy_poll_mutex);
static bool psy_poll_ready; /* protected by psy_poll_mutex */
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
	bool charging = false, hard_fault = false;
	int cur_vbat = 4500, cur_ibat = 0, cur_ibus = 0, cur_btemp = 480, cur_soc = 100;
	u64 now_ns = ktime_get_boottime_ns();
	unsigned long flags;

	if (!READ_ONCE(enable))
		return;

	psy = power_supply_get_by_name("battery");
	if (psy) {
		if (power_supply_get_property(psy, POWER_SUPPLY_PROP_CAPACITY, &val) == 0) {
			cur_soc = val.intval;
			atomic_set(&g_cached_soc, cur_soc);
			got_soc = true;
		}
		if (power_supply_get_property(psy, POWER_SUPPLY_PROP_TEMP, &val) == 0) {
			cur_btemp = val.intval;
			if (cur_btemp >= -100 && cur_btemp <= 850) {
				atomic_set(&g_cached_btemp, cur_btemp);
				atomic64_set(&g_btemp_ts_ns, (s64)now_ns);
				got_temp = true;
			}
		}
		if (power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &val) == 0) {
			int mv = val.intval > 100000 ? (val.intval / 1000) : val.intval;

			{
				union power_supply_propval vmax;
				bool design_dual = false;

				if (power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_MAX_DESIGN, &vmax) == 0 ||
				    power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_MAX, &vmax) == 0) {
					int dmv = vmax.intval > 100000 ? (vmax.intval / 1000) : vmax.intval;
					int mv1 = (mv > 5500) ? (mv / 2) : mv;

					if (dmv > 5500) {
						design_dual = true;
						dmv /= 2;
					}
					/*
					 * 静态满电截止电压必然高于当前带载端电压。若两者几乎相等，
					 * 说明该 psy 把 VOLTAGE_MAX(_DESIGN) 实现成了 voltage_now 的别名
					 * （实测 PKB110: voltage_max == voltage_now == 4319，真实 FV=4435，
					 * 且 voltage_max_design 读空才会走到 || 的第二个条件）。
					 * 这种样本一旦入库，vfull 就贴着 vbat 移动，四级刹车每拍都判越线，
					 * 实测把 30W 稳定充电打成 9W<->31W 振荡。故要求至少高出 30mV。
					 */
					if (dmv >= FV_SANE_MIN_MV && dmv <= FV_SANE_MAX_MV &&
					    !(mv1 >= 2500 && mv1 <= 5000 && dmv < mv1 + 30)) {
						atomic_set(&g_design_vfull_mv, dmv);
						atomic64_set(&g_design_ts_ns, (s64)now_ns);
					}
				}
				if (mv > 5500) {
					atomic_set(&g_is_dual_cell, 1);
					mv /= 2;
				} else if (mv >= 2500) {
					atomic_set(&g_is_dual_cell, design_dual ? 1 : 0);
				}
			}
			if (mv >= 2500 && mv <= 5000) {
				cur_vbat = mv;
				atomic_set(&g_cached_vbat, mv);
				atomic64_set(&g_vbat_ts_ns, (s64)now_ns);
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

	/* 读取 usb 节点：必要时回退检查 usb/online，同时采集真实母线电流 ibus 或通过 VBUS 反算（兼容 4:1/2:1/1:1/Buck） */
	psy = power_supply_get_by_name("usb");
	if (psy) {
		if (!got_status && !charging &&
		    power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &val) == 0 &&
		    val.intval > 0)
			charging = true;
		if (charging) {
			if (power_supply_get_property(psy, POWER_SUPPLY_PROP_CURRENT_NOW, &val) == 0) {
				int ma = val.intval;
				if (ma < 0)
					ma = -ma;
				if (ma > 50000)
					ma /= 1000;
				if (ma >= 100 && ma <= 15000)
					cur_ibus = ma;
			}
			if (cur_ibus == 0 && got_vbat && cur_ibat > 0 &&
			    power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &val) == 0) {
				int vbus_mv = val.intval > 100000 ? (val.intval / 1000) : val.intval;
				if (vbus_mv >= 4000 && vbus_mv <= 25000) {
					int pack_mv = atomic_read(&g_is_dual_cell) ? (cur_vbat * 2) : cur_vbat;
					int est = (int)div_s64((s64)pack_mv * (s64)cur_ibat, (s64)vbus_mv);
					if (est >= 100 && est <= 15000)
						cur_ibus = est;
				}
			}
		}
		power_supply_put(psy);
	}

	atomic_set(&g_cached_ibat_ma, charging ? cur_ibat : 0);
	atomic_set(&g_cached_ibus_ma, charging ? cur_ibus : 0);
	atomic_set(&g_cached_pwr_mw, (charging && got_vbat) ? ((cur_vbat * cur_ibat) / 1000) : 0);
	/* 新一次充电会话：cap 峰值重新学习，避免上一轮的高 cap 压制本轮让位判断 */
	if (charging && !atomic_read(&g_cached_charging))
		atomic_set(&g_cap_peak_100, 0);
	atomic_set(&g_cached_charging, charging ? 1 : 0);
	atomic_set(&g_psy_valid, (got_soc && got_temp) ? 1 : 0);

	if (!charging) {
		bool was_bypass = (atomic_xchg(&g_safe_bypass, 1) != 0);

		atomic_set(&g_fault_mask, FAULT_UNPLUG);
		g_bypass_clear_ticks = 0;
		if (!was_bypass)
			pr_info("svooc_tune: bypass ON (unplug/not_charging, soc=%d bt=%d vbat=%d)\n",
				cur_soc, cur_btemp, cur_vbat);
		if (++g_unplug_ticks >= 2) {
			g_had_hard_fault = false;
			atomic_set(&sm_stemp_latched, 0);
			atomic_set(&sm_btemp_latched, 0);
			atomic_set(&g_cached_shell_temp, 0);
			atomic_set(&g_puc_proto, PUC_PROTO_NONE);
			tune_lock(&flags);
			g_pps_seen_max_ma = 0;
			g_ufcs_seen_max_ma = 0;
			g_puc_last_proto = PUC_PROTO_NONE;
			puc_cur_idx = -1;
			if (g_puc.rows_off < 0)
				memset(&g_puc.bounds, 0, sizeof(g_puc.bounds));
			fas_reset_locked();
			tune_unlock(flags);
		}
	} else {
		int st = get_fresh_shell_temp(now_ns);
		int bt = atomic_read(&g_cached_btemp);
		int ap_t = atomic_read(&g_cached_ap_temp);
		int ap_ceil = READ_ONCE(ap_max_temp);
		int stop_s = READ_ONCE(g_active_cfg.stop_soc);
		u64 bt_ts = (u64)atomic64_read(&g_btemp_ts_ns);
		u64 vb_ts = (u64)atomic64_read(&g_vbat_ts_ns);
		u64 ap_ts = (u64)atomic64_read(&g_ap_ts_ns);
		int fmask = 0;

		g_unplug_ticks = 0;
		if (st <= 0 || st > 750)
			st = bt;

		/* 刚性安全监督器：传感器异常/超时、红线锁存、AP超限、高电量截止任一命中即原子旁路 */
		if (!got_soc || !got_temp || !got_vbat)
			fmask |= FAULT_SENSOR_MISSING;
		if ((now_ns >= bt_ts && (now_ns - bt_ts) > 10000000000ULL) ||
		    (now_ns >= vb_ts && (now_ns - vb_ts) > 10000000000ULL))
			fmask |= FAULT_SENSOR_TIMEOUT;
		if (temp_cooldown_active(st, bt))
			fmask |= FAULT_TEMP_COOLDOWN;
		if (ap_ceil > 0 && ap_t > 100 && ap_t <= 1050 &&
		    ap_ts != 0 && now_ns >= ap_ts && (now_ns - ap_ts) < 10000000000ULL &&
		    ap_t >= ap_ceil)
			fmask |= FAULT_AP_OVER_CEIL;
		if (stop_s < 100 && (cur_soc >= stop_s || (READ_ONCE(sm_soc_latched) && cur_soc > stop_s - 3)))
			fmask |= FAULT_STOP_SOC;

		hard_fault = (fmask != 0);
		atomic_set(&g_fault_mask, fmask);

		if (hard_fault) {
			bool was_bypass = (atomic_xchg(&g_safe_bypass, 1) != 0);

			g_bypass_clear_ticks = 0;
			g_had_hard_fault = true;
			tune_lock(&flags);
			if (!was_bypass)
				fas_reset_locked();
			fas_limit_reason = LIMIT_SAFE_BYPASS;
			tune_unlock(flags);
			if (!was_bypass)
				pr_info("svooc_tune: bypass ON (fault=%#x soc=%d/%d st=%d bt=%d ap=%d/%d vbat=%d)\n",
					fmask, cur_soc, stop_s, st, bt, ap_t, ap_ceil, cur_vbat);
		} else if (atomic_read(&g_safe_bypass)) {
			int cur_out;

			tune_lock(&flags);
			cur_out = fas_out_ma;
			tune_unlock(flags);
			/* 硬故障恢复严格执行 3 周期防抖；仅刚插电冷启动允许快速就绪 */
			if (++g_bypass_clear_ticks >= 3 || (!g_had_hard_fault && cur_out == 0)) {
				atomic_set(&g_safe_bypass, 0);
				g_bypass_clear_ticks = 0;
				g_had_hard_fault = false;
				pr_info("svooc_tune: bypass OFF (ready, soc=%d st=%d bt=%d ap=%d vbat=%d dual=%d)\n",
					cur_soc, st, bt, ap_t, cur_vbat, atomic_read(&g_is_dual_cell));
			}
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

	ret = kstrtobool(val, &v);
	if (ret)
		return ret;
	mutex_lock(&psy_poll_mutex);
	if (atomic_read(&g_unloading)) {
		ret = -EBUSY;
		goto out;
	}
	WRITE_ONCE(enable, v);
	/* Module arguments can be parsed before INIT_DELAYED_WORK. */
	if (!psy_poll_ready)
		goto out;
	if (v) {
		mod_delayed_work(system_wq, &psy_poll_dw, 0);
	} else {
		cancel_delayed_work_sync(&psy_poll_dw);
		atomic_set(&g_psy_valid, 0);
		atomic_set(&g_cached_charging, 0);
		atomic_set(&g_safe_bypass, 1);
		atomic_set(&g_cached_vbat, 4500);
		atomic_set(&g_cached_ibat_ma, 0);
		atomic_set(&g_cached_ibus_ma, 0);
		atomic_set(&g_cached_pwr_mw, 0);
		atomic_set(&g_vbat_valid, 0);
		atomic_set(&g_puc_proto, PUC_PROTO_NONE);
		g_unplug_ticks = 0;
		g_bypass_clear_ticks = 0;
		g_had_hard_fault = false;
		atomic_set(&g_ap_tz_prio, 0);
		atomic_set(&g_fault_mask, 0);
		tune_lock(&flags);
		g_pps_seen_max_ma = 0;
		g_ufcs_seen_max_ma = 0;
		g_puc_last_proto = PUC_PROTO_NONE;
		puc_cur_idx = -1;
		if (g_puc.rows_off < 0)
			memset(&g_puc.bounds, 0, sizeof(g_puc.bounds));
		fas_reset_locked();
		tune_unlock(flags);
	}
out:
	mutex_unlock(&psy_poll_mutex);
	return ret;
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
static int __maybe_unused eval_curve_locked(const struct curve_tbl *ct, int temp, int *idx_io)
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
	struct curve_tbl next_sv, next_puc, next_ufcs;
	unsigned long flags;
	int n, n_sv, n_puc, n_ufcs, i;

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
	n_ufcs = parse_curve_str(cfg_ufcs_curve, &next_ufcs);
	if (n_ufcs < 0) {
		pr_err("svooc_tune: invalid cfg_ufcs_curve '%s'\n", cfg_ufcs_curve);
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
	g_ufcs_curve = next_ufcs;
	sm_cur_idx = -1;
	vp_cur_idx = -1;
	puc_cur_idx = -1;
	g_pps_seen_max_ma = 0;
	g_ufcs_seen_max_ma = 0;
	g_puc_last_proto = PUC_PROTO_NONE;
	if (g_puc.rows_off < 0)
		memset(&g_puc.bounds, 0, sizeof(g_puc.bounds));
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

	pr_info("svooc_tune: hot-reloaded (mode=%d target=%d prof=%d steps=%d sv_curve=%d pps_curve=%d ufcs_curve=%d safe_max=%d batt_max=%d cool=%d stop_soc=%d full=%d)\n",
		next.ctrl_mode, next.target_temp, next.pid_profile,
		next.n_steps, next_sv.n_pts, next_puc.n_pts, next_ufcs.n_pts,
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
	int cmode, ttemp, pprof, fslope, fext, flimit, fieq;

	tune_lock(&flags);
	{
		const struct cgcl_bounds *b = g_cgcl.bounds.ready ? &g_cgcl.bounds : &g_puc.bounds;

		cmode = g_active_cfg.ctrl_mode;
		ttemp = g_active_cfg.target_temp;
		pprof = g_active_cfg.pid_profile;
		ready = (b->ready || voocphy_kp_ok || puc_kp_ok) ? 1 : 0;
		min_l = b->min_level;
		max_l = b->max_level;
		smax = b->safe_temp_max;
	}
	if (cmode == 0) {
		idx = sm_cur_idx;
		fslope = sm_last_slope;
	} else {
		idx = (puc_cur_idx >= 0 && vp_cur_idx < 0) ? puc_cur_idx :
		      (voocphy_kp_ok ? vp_cur_idx : sm_cur_idx);
		fslope = fas_slope;
	}
	ltemp = sm_last_temp;
	lout = sm_last_out;
	fext = fas_ext_heat;
	flimit = atomic_read(&g_safe_bypass) ? LIMIT_SAFE_BYPASS : fas_limit_reason;
	fieq = fas_ieq_ma;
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
	buf[n++] = ' ';
	n += int_str(buf + n, flimit);
	buf[n++] = ' ';
	n += int_str(buf + n, fieq);
	buf[n++] = '\n';
	return n;
}

static const struct kernel_param_ops status_ops = { .get = status_get };
module_param_cb(status, &status_ops, NULL, 0444);
MODULE_PARM_DESC(status, "read: kp_ok bounds_ready min_lvl max_lvl safe_temp_max cur_idx last_temp last_out calls overrides");

static int fas_diag_get(char *buf, const struct kernel_param *kp)
{
	unsigned long flags;
	u64 now_ns = ktime_get_boottime_ns();
	u64 st_ts = (u64)atomic64_read(&g_shell_ts_ns);
	u64 bt_ts = (u64)atomic64_read(&g_btemp_ts_ns);
	u64 ap_ts = (u64)atomic64_read(&g_ap_ts_ns);
	long st_age = (st_ts && now_ns >= st_ts) ? (long)((now_ns - st_ts) / 1000000ULL) : -1L;
	long bt_age = (bt_ts && now_ns >= bt_ts) ? (long)((now_ns - bt_ts) / 1000000ULL) : -1L;
	long ap_age = (ap_ts && now_ns >= ap_ts) ? (long)((now_ns - ap_ts) / 1000000ULL) : -1L;
	int out_ma, ieq_ma, delta, cap_ma, sb, ss, sa, ext, lim, mode, tgt, prof;

	tune_lock(&flags);
	mode = g_active_cfg.ctrl_mode;
	tgt = g_active_cfg.target_temp;
	prof = g_active_cfg.pid_profile;
	out_ma = fas_out_ma;
	ieq_ma = fas_ieq_ma;
	delta = fas_last_delta;
	cap_ma = fas_last_hw_cap_ma;
	sb = ch_batt.slope_d10_per_min;
	ss = ch_shell.slope_d10_per_min;
	sa = ch_ap.slope_d10_per_min;
	ext = fas_ext_heat;
	lim = atomic_read(&g_safe_bypass) ? LIMIT_SAFE_BYPASS : fas_limit_reason;
	tune_unlock(flags);

	return scnprintf(buf, PAGE_SIZE,
		"en=%d chg=%d bypass=%d fault=%#x mode=%d tgt=%d prof=%d "
		"soc=%d vbat=%d/%d ibat=%d dual=%d pwr=%dW "
		"st=%d(%ldms) bt=%d(%ldms) ap=%d(%ldms,p%d) "
		"slope=%d/%d/%d ext=%d lim=%d d=%d out=%d ieq=%d cap=%d "
		"vp_reg=%d vp_ok=%d vp_can=%d\n",
		READ_ONCE(enable) ? 1 : 0, atomic_read(&g_cached_charging),
		atomic_read(&g_safe_bypass), atomic_read(&g_fault_mask),
		mode, tgt, prof,
		atomic_read(&g_cached_soc), atomic_read(&g_cached_vbat), get_vfull_mv(),
		atomic_read(&g_cached_ibat_ma), atomic_read(&g_is_dual_cell),
		atomic_read(&g_cached_pwr_mw) / 1000,
		atomic_read(&g_cached_shell_temp), st_age,
		atomic_read(&g_cached_btemp), bt_age,
		atomic_read(&g_cached_ap_temp), ap_age, atomic_read(&g_ap_tz_prio),
		sb, ss, sa, ext, lim, delta, out_ma, ieq_ma, cap_ma,
		voocphy_registered ? 1 : 0, READ_ONCE(voocphy_kp_ok) ? 1 : 0,
		atomic_read(&g_vp_canary));
}

static const struct kernel_param_ops fas_diag_ops = { .get = fas_diag_get };
module_param_cb(fas_diag, &fas_diag_ops, NULL, 0444);

/*
 * hw_raw: 只读诊断快照，直接暴露原厂仲裁链上的四个原始限值，
 * 用于判定 hw_cap 究竟被 cur_max / full_lim / temp_curr / spec_curr 中的哪一个按住。
 */
static int hw_raw_get(char *buf, const struct kernel_param *kp)
{
	u64 now = ktime_get_boottime_ns();
	u64 fts = (u64)atomic64_read(&g_fv_max_ts_ns);
	long fv_age = -1;

	if (fts != 0 && now >= fts)
		fv_age = (long)((now - fts) / 1000000000ULL);

	return scnprintf(buf, PAGE_SIZE,
			 "cur_max=%d stock=%d ours=%d target=%d cap=%d "
			 "full_lim=%d temp_curr=%d spec_curr=%d "
			 "vfull=%d vbat=%d soc=%d relax=%d step=%d raise=%d restore=%d vbrake=%d "
			 "cliff=%d ncliff=%d band=%d,%d,%d,%d floor=%d/%d hwmax=%d fb=%d "
			 "fv=%d dv=%d socmin=%d fvage=%lds "
			 "vcell=%d ir=%d/%d peak=%d yld=%d\n",
			 atomic_read(&g_ladder_cur_max), atomic_read(&g_ladder_stock),
			 atomic_read(&g_ladder_ours), atomic_read(&g_ladder_target),
			 atomic_read(&g_ladder_cap),
			 atomic_read(&g_ladder_full), atomic_read(&g_ladder_tempc),
			 atomic_read(&g_ladder_specc),
			 get_vfull_mv(), atomic_read(&g_cached_vbat),
			 atomic_read(&g_cached_soc),
			 READ_ONCE(relax_cur_max) ? 1 : 0, READ_ONCE(relax_step),
			 atomic_read(&stat_ladder_raise), atomic_read(&stat_ladder_restore),
			 atomic_read(&stat_vbrake),
			 atomic_read(&g_cliff_vbat_mv), atomic_read(&stat_cliff),
			 READ_ONCE(vbrake_p1), READ_ONCE(vbrake_p2),
			 READ_ONCE(vbrake_p3), READ_ONCE(vbrake_p4),
			 READ_ONCE(vbrake_floor_ma), READ_ONCE(vbrake_floor_pct),
			 hw_cap_ceiling_100(), READ_ONCE(vfull_fallback_mv),
			 atomic_read(&g_cached_fv_max_mv), atomic_read(&g_design_vfull_mv),
			 READ_ONCE(vbrake_soc_min), fv_age,
			 vcmp_cell_mv(atomic_read(&g_cached_vbat)),
			 READ_ONCE(ir_comp) ? 1 : 0, READ_ONCE(ir_mohm),
			 atomic_read(&g_cap_peak_100), atomic_read(&stat_oem_yield));
}

static const struct kernel_param_ops hw_raw_ops = { .get = hw_raw_get };
module_param_cb(hw_raw, &hw_raw_ops, NULL, 0444);
MODULE_PARM_DESC(hw_raw, "read: raw voocphy arbitration values (cur_max/full_lim/temp_curr/spec_curr)");
MODULE_PARM_DESC(fas_diag, "read: human-readable FAS diagnostic snapshot");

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

/* 探进模式（功率优先）状态机：高温立即降档，降温满足滞回+稳态等待+斜率上限后试探升档（调用方需持有 tune_lock） */
static int probe_eval_level_locked(u64 now_ns, int temp)
{
	int i;

	if (sm_slope_ts_ns == 0) {
		sm_slope_ts_ns = now_ns;
		sm_slope_temp = temp;
		sm_slope_ready = false;
	} else {
		u64 dt_s = (now_ns - sm_slope_ts_ns) / 1000000000ULL;

		if (dt_s >= 15) {
			sm_last_slope = (int)((temp - sm_slope_temp) * 60 / (s64)dt_s);
			sm_slope_ready = true;
			if (dt_s >= 30) {
				sm_slope_ts_ns = now_ns;
				sm_slope_temp = temp;
			}
		}
	}

	if (sm_cur_idx < 0 || sm_cur_idx >= g_active_cfg.n_steps) {
		sm_cur_idx = g_active_cfg.n_steps - 1;
		for (i = 0; i < g_active_cfg.n_steps; i++) {
			if (temp <= g_active_cfg.steps[i].temp_max) {
				sm_cur_idx = i;
				break;
			}
		}
		sm_hold_start_ns = now_ns;
	} else {
		while (sm_cur_idx < g_active_cfg.n_steps - 1 &&
		       temp > g_active_cfg.steps[sm_cur_idx].temp_max) {
			sm_cur_idx++;
			sm_hold_start_ns = now_ns;
		}
		if (sm_cur_idx > 0) {
			int up_thr = g_active_cfg.steps[sm_cur_idx - 1].temp_max -
				     g_active_cfg.hyst_temp;
			u64 held_s = (now_ns - sm_hold_start_ns) / 1000000000ULL;

			if (temp <= up_thr &&
			    held_s >= (u64)g_active_cfg.probe_hold_s &&
			    sm_slope_ready &&
			    sm_last_slope <= g_active_cfg.max_slope) {
				sm_cur_idx--;
				sm_hold_start_ns = now_ns;
			}
		}
	}
	return g_active_cfg.steps[sm_cur_idx].level;
}

static int probe_map_range(int lvl, int min_out, int max_out)
{
	int i, sv_min, sv_max;

	if (max_out <= min_out || g_active_cfg.n_steps <= 0)
		return max_out;
	sv_min = g_active_cfg.steps[0].level;
	sv_max = g_active_cfg.steps[0].level;
	for (i = 1; i < g_active_cfg.n_steps; i++) {
		if (g_active_cfg.steps[i].level < sv_min)
			sv_min = g_active_cfg.steps[i].level;
		if (g_active_cfg.steps[i].level > sv_max)
			sv_max = g_active_cfg.steps[i].level;
	}
	if (sv_max > sv_min)
		return clamp(min_out + (lvl - sv_min) * (max_out - min_out) / (sv_max - sv_min),
			     min_out, max_out);
	return max_out;
}

static int strategy_ret_common(struct cgcl_ctx *ctx, struct pt_regs *regs,
			       struct strat_desc *sd, bool is_puc)
{
	int ret = (int)regs->regs[0];
	unsigned long flags;
	s32 shell_temp = 0;
	u64 now_ns;
	int out_lvl = -1, soc, btemp;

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

	out_lvl = probe_eval_level_locked(now_ns, shell_temp);
	if (sd->bounds.max_level > 100)
		out_lvl = probe_map_range(out_lvl, sd->bounds.min_level, sd->bounds.max_level);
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

	if (voocphy_kp_ok) {
		int ret = (int)regs->regs[0];
		int soc, btemp, stemp, stop_s, want = 0;
		s32 cur;
		unsigned long flags;

		if (ret < 0 || !kaddr_valid(ctx->out_ptr) || (ctx->out_ptr & 3))
			return 0;
		if (!READ_ONCE(enable) || !atomic_read(&g_psy_valid) ||
		    !atomic_read(&g_cached_charging) || atomic_read(&g_safe_bypass))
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
	int temp, soc, btemp, lvl, min_ma, max_ma, pproto;
	int *seen_max_p;
	const struct cgcl_bounds *pb;
	u64 now_ns;

	if (ret < 0 || !kaddr_valid(ctx->out_ptr) || (ctx->out_ptr & 3))
		return 0;

	cur_ma = READ_ONCE(*(s32 *)ctx->out_ptr);
	if (cur_ma <= 0)
		return 0;

	atomic_inc(&stat_calls);
	soc = atomic_read(&g_cached_soc);
	btemp = atomic_read(&g_cached_btemp);
	pproto = atomic_read(&g_puc_proto);
	now_ns = ktime_get_boottime_ns();

	tune_lock(&flags);
	if (!g_puc.bounds.ready && g_puc.rows_off >= 0)
		detect_bounds_locked(ctx->cgcl, &g_puc, 15000);

	if (pproto != PUC_PROTO_NONE && pproto != g_puc_last_proto) {
		puc_cur_idx = -1;
		g_puc_last_proto = pproto;
		if (g_puc.rows_off < 0) {
			g_puc.bounds.min_level = 0;
			g_puc.bounds.max_level = 0;
		}
	}
	seen_max_p = (pproto == PUC_PROTO_UFCS) ? &g_ufcs_seen_max_ma : &g_pps_seen_max_ma;
	if (cur_ma <= 12000) {
		if (cur_ma > *seen_max_p)
			*seen_max_p = cur_ma;
		if (g_puc.rows_off < 0) {
			g_puc.bounds.ready = true;
			if (g_puc.bounds.min_level == 0 || cur_ma < g_puc.bounds.min_level)
				g_puc.bounds.min_level = cur_ma;
			if (*seen_max_p > g_puc.bounds.max_level)
				g_puc.bounds.max_level = *seen_max_p;
			g_puc.bounds.safe_temp_max = g_active_cfg.max_safe_temp;
		}
	}

	if (!READ_ONCE(enable) || !atomic_read(&g_psy_valid) ||
	    !atomic_read(&g_cached_charging) || atomic_read(&g_safe_bypass)) {
		tune_unlock(flags);
		return 0;
	}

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

	pb = g_puc.bounds.ready ? &g_puc.bounds : (g_cgcl.bounds.ready ? &g_cgcl.bounds : NULL);
	if (temp < -400 || temp > 750 ||
	    temp_cooldown_active(temp, btemp) ||
	    (pb && temp >= pb->safe_temp_max) ||
	    (g_cgcl.bounds.ready && temp >= g_cgcl.bounds.safe_temp_max)) {
		puc_cur_idx = -1;
		sm_cur_idx = -1;
		fas_reset_locked();
		tune_unlock(flags);
		return 0;
	}

	/* 以当前协议实测原厂峰值电流为上界（未观察到高电流前保守限制在 5000mA），避免硬编码 11A 越界 */
	max_ma = *seen_max_p > 3000 ? *seen_max_p : 5000;
	if (g_puc.bounds.ready && g_puc.rows_off >= 0 &&
	    g_puc.bounds.max_level > 100 && max_ma > g_puc.bounds.max_level)
		max_ma = g_puc.bounds.max_level;
	if (g_cgcl.bounds.ready && g_cgcl.bounds.max_level > 100 &&
	    max_ma > g_cgcl.bounds.max_level)
		max_ma = g_cgcl.bounds.max_level;

	if (g_active_cfg.ctrl_mode == 1) {
		int raw_st = get_fresh_shell_temp(now_ns);
		int hw_cap_100, t100, l_out, l_ieq, l_d, l_cap, l_sb, l_ss, l_sa, l_ext, l_lim;
		bool force_dbg;

		hw_cap_100 = clamp((max_ma + 50) / 100, 8, hw_cap_ceiling_100());
		t100 = fas_step_locked(now_ns, raw_st, btemp, (cur_ma + 50) / 100, hw_cap_100);
		target_ma = clamp(t100 * 100, 500, max_ma);
		sm_last_out = t100;
		l_out = fas_out_ma; l_ieq = fas_ieq_ma; l_d = fas_last_delta; l_cap = fas_last_hw_cap_ma;
		l_sb = ch_batt.slope_d10_per_min; l_ss = ch_shell.slope_d10_per_min; l_sa = ch_ap.slope_d10_per_min;
		l_ext = fas_ext_heat; l_lim = fas_limit_reason;
		force_dbg = (fas_last_dbg_ns == 0 && l_ext != EXT_HEAT_NONE);
		if (force_dbg)
			fas_last_dbg_ns = now_ns;
		tune_unlock(flags);
		fas_maybe_log_unlocked("puc", now_ns, raw_st, btemp, l_out, l_ieq, l_d, l_cap,
				       l_sb, l_ss, l_sa, l_ext, l_lim, force_dbg);
		if (target_ma > 0 && target_ma != cur_ma) {
			WRITE_ONCE(*(s32 *)ctx->out_ptr, target_ma);
			atomic_inc(&stat_overrides);
		}
		return 0;
	}

	/* ctrl_mode == 0: 探进模式（功率优先），低温段满跑当前协议峰值上限，高温按阶梯回落并斜率探进回升 */
	lvl = probe_eval_level_locked(now_ns, temp);
	min_ma = min(cur_ma, max_ma);
	if (min_ma > 3000)
		min_ma = 3000;
	if (min_ma < 1500 && max_ma >= 1500)
		min_ma = 1500;
	target_ma = probe_map_range(lvl, min_ma, max_ma);
	puc_cur_idx = sm_cur_idx;
	sm_last_out = (target_ma + 50) / 100;
	tune_unlock(flags);

	if (target_ma > 0 && target_ma != cur_ma) {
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
	int soc, btemp, vbat, raw_stemp, stemp, target_100, hw_cap_100;
	u32 temp_curr = 0, spec_curr = 0, cur_max = 0, full_lim = 0;

	if (!READ_ONCE(enable) || !atomic_read(&g_psy_valid) ||
	    !atomic_read(&g_cached_charging) || atomic_read(&g_safe_bypass))
		return 0;
	if (atomic_read(&g_vp_canary) < 0)
		return 0;
	if (!kaddr_valid(chip) || (chip & 7))
		return 0;

	soc = atomic_read(&g_cached_soc);
	btemp = atomic_read(&g_cached_btemp);
	vbat = atomic_read(&g_cached_vbat);
	now_ns = ktime_get_boottime_ns();
	/* 保留 15s 内新鲜拟合壳温用于闭环判断；超时或无壳温时自动回退电芯单回路 */
	raw_stemp = get_fresh_shell_temp(now_ns);
	stemp = (raw_stemp > 0 && raw_stemp <= 750) ? raw_stemp : btemp;

	/* 严守原厂硬件规格上限（fail-closed）：必须成功读取且校验通过才允许接管 */
	if (g_voocphy.off_temp < 0 || g_voocphy.off_spec < 0)
		return 0;
	if (!rd_u32_checked(chip + (unsigned long)g_voocphy.off_temp, &temp_curr) ||
	    temp_curr == 0 || temp_curr > 150) {
		if (atomic_xchg(&g_vp_canary, -1) != -1) {
			WRITE_ONCE(voocphy_kp_ok, false);
			pr_err("svooc_tune: voocphy canary tripped on temp_curr=%u, disabled!\n", temp_curr);
		}
		return 0;
	}
	if (!rd_u32_checked(chip + (unsigned long)g_voocphy.off_spec, &spec_curr) ||
	    spec_curr > 150) {
		if (atomic_xchg(&g_vp_canary, -1) != -1) {
			WRITE_ONCE(voocphy_kp_ok, false);
			pr_err("svooc_tune: voocphy canary tripped on spec_curr=%u, disabled!\n", spec_curr);
		}
		return 0;
	}
	/* 首次运行态全字段只读体检（Canary）：任一字段值异常则永久熔断 voocphy 接管 */
	if (atomic_read(&g_vp_canary) == 0) {
		u32 c_max = 0, c_ap = 0, c_full = 0;
		bool c_ok = rd_u32_checked(chip + (unsigned long)g_voocphy.off_max, &c_max) &&
			    c_max > 0 && c_max <= hw_cap_ceiling_100() &&
			    rd_u32_checked(chip + (unsigned long)g_voocphy.off_ap, &c_ap) &&
			    c_ap <= hw_cap_ceiling_100();

		if (c_ok && g_voocphy.off_full >= 0)
			c_ok = rd_u32_checked(chip + (unsigned long)g_voocphy.off_full, &c_full) &&
			       c_full <= hw_cap_ceiling_100();
		if (!c_ok) {
			if (atomic_xchg(&g_vp_canary, -1) != -1) {
				WRITE_ONCE(voocphy_kp_ok, false);
				pr_err("svooc_tune: voocphy canary tripped (max=%u ap=%u full=%u), disabled!\n",
				       c_max, c_ap, c_full);
			}
			return 0;
		}
		if (atomic_cmpxchg(&g_vp_canary, 0, 1) < 0)
			return 0;
	}
	if (!rd_u32_checked(chip + (unsigned long)g_voocphy.off_max, &cur_max) ||
	    cur_max > 150)
		return 0;

	/*
	 * 阶梯所有权跟踪：区分"原厂自己改了档"与"我们写入的值"。
	 * 原厂若覆盖了我们的写入，立即放弃接管并同步基准，避免与其反复拉锯。
	 */
	{
		int ours = atomic_read(&g_ladder_ours);

		atomic_set(&g_ladder_cur_max, (int)cur_max);
		atomic_set(&g_ladder_tempc, (int)temp_curr);
		atomic_set(&g_ladder_specc, (int)spec_curr);
		if (ours != 0 && (int)cur_max != ours) {
			atomic_set(&g_ladder_ours, 0);
			atomic_set(&g_ladder_stock, (int)cur_max);
		} else if (ours == 0) {
			atomic_set(&g_ladder_stock, (int)cur_max);
		}
	}

	/*
	 * 严守原厂电压阶梯 cur_max (chip->off_max / fastchg_curv2)，默认绝不覆写 off_max：
	 * - 向下覆写 off_max 会形成自锁棘轮（降温后永不恢复）；
	 * - 向上抬高 off_max 会绕过原厂电压/内阻阶梯，实测在 68% 电量高内阻电芯上会瞬间把 gauge_vbatt 顶到 4528mV 触发硬件断充归 0W！
	 * 控流目标统一写入 chip->off_ap，由原厂 min(off_max, off_ap, temp_curr, spec_curr, full_limit) 仲裁。
	 * 例外：relax_cur_max=1 时，仅在低 SOC 恒流段按 relax_step 限速向上放行，
	 * 并在离开安全区后立即写回原厂基准值（见 off_ap 写入后的对称回落逻辑）。
	 */
	{
		bool cc_safe = false;

		if (atomic_read(&g_vbat_valid)) {
			u64 vbat_ts = (u64)atomic64_read(&g_vbat_ts_ns);

			if (now_ns >= vbat_ts && (now_ns - vbat_ts) < 10ULL * 1000000000ULL &&
			    vbat > 2500 && cur_max > 15 && soc < 60)
				cc_safe = true;
		}
		hw_cap_100 = (int)temp_curr;
		if (spec_curr > 0 && (int)spec_curr < hw_cap_100)
			hw_cap_100 = (int)spec_curr;
		if (cur_max > 0 && cur_max <= hw_cap_ceiling_100() && (int)cur_max < hw_cap_100) {
			/*
			 * 默认严格采纳原厂阶梯（9a18ac0 行为）。
			 * 仅在 relax_cur_max=1 且同时满足低 SOC / 电压余量时，才让 cur_max
			 * 退出硬上限，交由下方按 relax_step 限速放行逻辑接管；
			 * 否则 target_100 会被 hw_cap 夹住，放行分支永不触发。
			 */
			bool allow_raise = READ_ONCE(relax_cur_max) && cc_safe &&
					   soc < clamp(READ_ONCE(relax_soc_max), 0, 90) &&
					   atomic_read(&g_vbat_valid) &&
					   vbat < get_vfull_mv() -
						  clamp(READ_ONCE(relax_vmargin_mv), 30, 300);

			if (!allow_raise)
				hw_cap_100 = (int)cur_max;
		}
		/* 联动原厂 FCL 实时过压限流 (full_lim > 15)：直接纳入上限，零硬编码适配各机型电荷泵压降 */
		if (g_voocphy.off_full >= 0 &&
		    rd_u32_checked(chip + (unsigned long)g_voocphy.off_full, &full_lim) &&
		    full_lim > 15 && full_lim <= hw_cap_ceiling_100() && (int)full_lim < hw_cap_100)
			hw_cap_100 = (int)full_lim;
		atomic_set(&g_ladder_full, (int)full_lim);
		if (hw_cap_100 < 5)
			return 0;
		if (hw_cap_100 > hw_cap_ceiling_100())
			hw_cap_100 = hw_cap_ceiling_100();
		atomic_set(&g_ladder_cap, hw_cap_100);
		if (hw_cap_100 > atomic_read(&g_cap_peak_100))
			atomic_set(&g_cap_peak_100, hw_cap_100);

		tune_lock(&flags);
		if (g_active_cfg.stop_soc < 100) {
			if (soc >= g_active_cfg.stop_soc) {
				WRITE_ONCE(sm_soc_latched, true);
				vp_cur_idx = -1;
				sm_cur_idx = -1;
				fas_reset_locked();
				tune_unlock(flags);
				return 0;
			}
			if (sm_soc_latched && soc > g_active_cfg.stop_soc - 3) {
				vp_cur_idx = -1;
				sm_cur_idx = -1;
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
			sm_cur_idx = -1;
			fas_reset_locked();
			tune_unlock(flags);
			return 0;
		}

		{
			int l_out = 0, l_ieq = 0, l_d = 0, l_cap = 0;
			int l_sb = 0, l_ss = 0, l_sa = 0, l_ext = 0, l_lim = 0;
			bool is_fas = (g_active_cfg.ctrl_mode == 1), force_dbg = false;

			if (is_fas) {
				target_100 = fas_step_locked(now_ns, raw_stemp, btemp, (int)cur_max, hw_cap_100);
				vp_cur_idx = fas_ext_heat ? -2 : 0;
				l_out = fas_out_ma; l_ieq = fas_ieq_ma; l_d = fas_last_delta; l_cap = fas_last_hw_cap_ma;
				l_sb = ch_batt.slope_d10_per_min; l_ss = ch_shell.slope_d10_per_min; l_sa = ch_ap.slope_d10_per_min;
				l_ext = fas_ext_heat; l_lim = fas_limit_reason;
				force_dbg = (fas_last_dbg_ns == 0 && l_ext != EXT_HEAT_NONE);
				if (force_dbg)
					fas_last_dbg_ns = now_ns;
			} else {
				/* ctrl_mode == 0: 探进模式（功率优先），低温首档直接跑满硬件/电压上限，升温逐档回落并斜率探进 */
				int lvl = probe_eval_level_locked(now_ns, stemp);
				int min_100 = min(hw_cap_100, clamp(hw_cap_100 / 3, 15, 25));

				target_100 = probe_map_range(lvl, min_100, hw_cap_100);
				vp_cur_idx = sm_cur_idx;
			}
			sm_last_out = target_100;
			tune_unlock(flags);
			if (is_fas)
				fas_maybe_log_unlocked("voocphy", now_ns, raw_stemp, btemp, l_out, l_ieq, l_d, l_cap,
						       l_sb, l_ss, l_sa, l_ext, l_lim, force_dbg);
		}

		atomic_inc(&stat_calls);

		WRITE_ONCE(*(u32 *)(chip + (unsigned long)g_voocphy.off_ap), (u32)target_100);
		atomic_set(&g_ladder_target, target_100);

		/*
		 * 原厂电压阶梯向上放行 + 对称回落（默认关闭）。
		 * 四重门限共同防止 9a18ac0 描述的 OVP 归零：
		 *   1. 仅在低 SOC 恒流段（soc < relax_soc_max）
		 *   2. 每拍抬升不超过 relax_step，避免端电压阶跃冲顶
		 *   3. 端电压逼近 vfull - relax_vmargin_mv 即停止抬升
		 *   4. 一旦离开安全区，立即写回原厂基准值，杜绝高位残留
		 */
		{
			int ours = atomic_read(&g_ladder_ours);
			int stock = atomic_read(&g_ladder_stock);
			int step = clamp(READ_ONCE(relax_step), 0, 50);
			int soc_max = clamp(READ_ONCE(relax_soc_max), 0, 90);
			int vmargin = clamp(READ_ONCE(relax_vmargin_mv), 30, 300);
			bool safe = cc_safe && soc < soc_max && stock > 0 && step > 0 &&
				    atomic_read(&g_vbat_valid) &&
				    vbat < get_vfull_mv() - vmargin;

			if (READ_ONCE(relax_cur_max) && safe &&
			    (int)cur_max < (int)target_100) {
				int base = ours ? ours : (int)cur_max;
				int next = min_t(int, (int)target_100, base + step);

				if (next > (int)cur_max) {
					WRITE_ONCE(*(u32 *)(chip + (unsigned long)g_voocphy.off_max),
						   (u32)next);
					atomic_set(&g_ladder_ours, next);
					atomic_inc(&stat_ladder_raise);
				}
			} else if (ours != 0) {
				WRITE_ONCE(*(u32 *)(chip + (unsigned long)g_voocphy.off_max),
					   (u32)stock);
				atomic_set(&g_ladder_ours, 0);
				atomic_inc(&stat_ladder_restore);
			}
		}

		/* 仅解除原厂异常 6W 锁流 (full_lim <= 15，且原厂电压阶梯 cur_max > 15 处于低电量区)；绝不覆写正常 FCL 过压限流 */
		if (cc_safe && g_voocphy.off_full >= 0 && READ_ONCE(bypass_full_limit) &&
		    rd_u32_checked(chip + (unsigned long)g_voocphy.off_full, &full_lim) &&
		    full_lim > 0 && full_lim <= 15 && full_lim < (u32)target_100) {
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
	if (!ctx->tz || !ctx->temp || !kaddr_valid((unsigned long)ctx->temp))
		return 0;
	{
		const char *tz_type;
		int prio = 0, cur_prio;
		bool allow_spoof = false;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 10, 0)
		tz_type = thermal_zone_device_type(ctx->tz);
#else
		tz_type = ctx->tz->type;
#endif
		if (!tz_type)
			return 0;
		/* 跨平台 AP/主板温区白名单：仅板温/PMIC 温区允许封顶伪造，CPU/SoC 结温温区仅只读采样绝不伪造 */
		if (strcmp(tz_type, "ap_ntc") == 0) {
			prio = 5; allow_spoof = true;
		} else if (strcmp(tz_type, "sys-therm-0") == 0 ||
			   strcmp(tz_type, "quiet-therm") == 0 ||
			   strcmp(tz_type, "xo-therm") == 0 ||
			   strcmp(tz_type, "board_temp") == 0) {
			prio = 4; allow_spoof = true;
		} else if (strcmp(tz_type, "pm7550ba_tz") == 0 ||
			   strcmp(tz_type, "pm8550b_tz") == 0 ||
			   strcmp(tz_type, "pm8550_tz") == 0 ||
			   strcmp(tz_type, "pmk8550_tz") == 0) {
			prio = 3; allow_spoof = true;
		} else if (strcmp(tz_type, "soc_max") == 0 ||
			   strcmp(tz_type, "mtktscpu") == 0) {
			prio = 2; allow_spoof = false;
		} else {
			return 0;
		}

		/* 始终先记录未篡改的真实 AP 温度；按优先级锁定单一温区防止多传感器并存时乒乓串扰 */
		t = READ_ONCE(*ctx->temp);
		cur_prio = atomic_read(&g_ap_tz_prio);
		if (t > 10000 && t <= 105000 && prio >= cur_prio) {
			if (prio > cur_prio && atomic_cmpxchg(&g_ap_tz_prio, cur_prio, prio) == cur_prio)
				pr_info("svooc_tune: locked AP thermal zone '%s' (prio=%d, spoof=%d, t=%d)\n",
					tz_type, prio, allow_spoof ? 1 : 0, t / 100);
			atomic_set(&g_cached_ap_temp, t / 100);
			atomic64_set(&g_ap_ts_ns, (s64)ktime_get_boottime_ns());
		}
		if (!allow_spoof)
			return 0;
	}

	if (!READ_ONCE(enable) || !atomic_read(&g_psy_valid) ||
	    !atomic_read(&g_cached_charging) || atomic_read(&g_safe_bypass))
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

#define CPA_PROTO_PD   1
#define CPA_PROTO_PPS  2
#define CPA_PROTO_VOOC 3
#define CPA_PROTO_UFCS 4

static bool proto_is_blocked(int mode, int ptype)
{
	switch (mode) {
	case 1: /* 禁用 UFCS */
		return ptype == CPA_PROTO_UFCS;
	case 2: /* 仅允许 SVOOC/VOOC (屏蔽 UFCS / PPS) */
		return ptype == CPA_PROTO_UFCS || ptype == CPA_PROTO_PPS;
	case 3: /* 仅允许 PPS/PD (屏蔽 VOOC / UFCS) */
		return ptype == CPA_PROTO_VOOC || ptype == CPA_PROTO_UFCS;
	case 4: /* 仅允许 UFCS (屏蔽 VOOC / PPS) */
		return ptype == CPA_PROTO_VOOC || ptype == CPA_PROTO_PPS;
	default:
		return false;
	}
}

static bool is_known_votable_name(const char *s)
{
	static const char *const known[] = {
		"VOOC_CURR", "PPS_CURR", "UFCS_CURR", "WIRED_FCC", "WIRED_ICL",
		"VOOC_NOT_ALLOW", "VOOC_DISABLE", "UFCS_NOT_ALLOW", "UFCS_DISABLE",
		"PPS_NOT_ALLOW", "PPS_DISABLE", "COOL_DOWN", "CHG_DISABLE",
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
	bool led_on = READ_ONCE(bypass_led_on);
	bool smart_chg = READ_ONCE(bypass_smart_chg);
	char vname[28];
	char cname[28];
	int soc, btemp, stemp, stop_s, batt_max, safe_max, pmode;
	bool is_vooc_allow, is_vooc_disable, is_cool_down, have_vname = false;

	if (!READ_ONCE(enable) || !kaddr_valid(client_ptr))
		return 0;

	pmode = clamp(READ_ONCE(proto_mode), 0, 4);

	/*
	 * 协议控制独立于 g_cached_charging / g_safe_bypass：
	 * 刚插电进入 switch_check_work 时即截断被屏蔽协议的 *_DISABLE / *_NOT_ALLOW，
	 * 让驱动立即调用 oplus_cpa_switch_end() 切换到目标协议。
	 */
	if (pmode != 0) {
		if (!get_votable_name(votable_ptr, vname, sizeof(vname)))
			return 0;
		have_vname = true;
		if (proto_is_blocked(pmode, CPA_PROTO_UFCS) &&
		    (strcmp(vname, "UFCS_DISABLE") == 0 ||
		     strcmp(vname, "UFCS_NOT_ALLOW") == 0)) {
			regs->regs[2] = 1;
			regs->regs[3] = 1;
			return 0;
		}
		if (proto_is_blocked(pmode, CPA_PROTO_PPS) &&
		    (strcmp(vname, "PPS_DISABLE") == 0 ||
		     strcmp(vname, "PPS_NOT_ALLOW") == 0)) {
			regs->regs[2] = 1;
			regs->regs[3] = 1;
			return 0;
		}
		if (proto_is_blocked(pmode, CPA_PROTO_VOOC) &&
		    (strcmp(vname, "VOOC_DISABLE") == 0 ||
		     strcmp(vname, "VOOC_NOT_ALLOW") == 0)) {
			regs->regs[2] = 1;
			regs->regs[3] = 1;
			return 0;
		}
	}

	if (!atomic_read(&g_psy_valid) || !atomic_read(&g_cached_charging) ||
	    atomic_read(&g_safe_bypass))
		return 0;

	soc = atomic_read(&g_cached_soc);
	btemp = atomic_read(&g_cached_btemp);
	stop_s = READ_ONCE(g_active_cfg.stop_soc);
	batt_max = READ_ONCE(g_active_cfg.batt_max_temp);
	if (stop_s < 100 && (soc >= stop_s || (READ_ONCE(sm_soc_latched) && soc > stop_s - 3)))
		return 0;
	if (btemp >= batt_max || atomic_read(&sm_stemp_latched) || atomic_read(&sm_btemp_latched))
		return 0;

	if (!have_vname && !get_votable_name(votable_ptr, vname, sizeof(vname)))
		return 0;

	/* 只读监听 FV_MAX 投票以动态获取本机实时满电截止电压（绝不修改 FV_MAX） */
	if (strcmp(vname, "FV_MAX") == 0) {
		if (regs->regs[2]) {
			int fv = (int)regs->regs[3];

			if (fv > 100000)
				fv /= 1000;
			if (fv > 5500)
				fv /= 2;
			if (fv >= FV_SANE_MIN_MV && fv <= FV_SANE_MAX_MV) {
				/* 单调取大：临时降 CV 的投票不得覆盖已学到的真实 FV */
				if (fv > atomic_read(&g_cached_fv_max_mv))
					atomic_set(&g_cached_fv_max_mv, fv);
				atomic64_set(&g_fv_max_ts_ns,
					     (s64)ktime_get_boottime_ns());
			}
		}
		return 0;
	}

	is_vooc_allow = (strcmp(vname, "VOOC_NOT_ALLOW") == 0);
	is_vooc_disable = (strcmp(vname, "VOOC_DISABLE") == 0);
	is_cool_down = (strcmp(vname, "COOL_DOWN") == 0);
	if (!is_vooc_allow && !is_vooc_disable && !is_cool_down && !is_curr_votable(vname))
		return 0;

	if (regs->regs[2]) {
		if (strcmp(vname, "UFCS_CURR") == 0)
			atomic_set(&g_puc_proto, PUC_PROTO_UFCS);
		else if (strcmp(vname, "PPS_CURR") == 0)
			atomic_set(&g_puc_proto, PUC_PROTO_PPS);
	}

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
	if (t > 0 && t <= 800) {
		atomic_set(&g_cached_shell_temp, t);
		atomic64_set(&g_shell_ts_ns, (s64)ktime_get_boottime_ns());
	}

	if (!READ_ONCE(enable) || !atomic_read(&g_psy_valid) ||
	    !atomic_read(&g_cached_charging) || atomic_read(&g_safe_bypass))
		return 0;
	/* 仅当至少存在一条健康控流通路时才伪造壳温，防止 voocphy 熔断后原厂温控失明 */
	if (!((READ_ONCE(voocphy_kp_ok) && atomic_read(&g_vp_canary) >= 0) ||
	      puc_kp_ok || kp_ok))
		return 0;

	btemp = atomic_read(&g_cached_btemp);
	/* 无论当前壳温是否低于 38°C，均先更新过温冷却回差锁存状态 */
	if (t > 0 && t <= 750 && temp_cooldown_active(t, btemp))
		return 0;

	/* 动态假壳温锚点：不超过 38.0°C 且低于用户 target_temp 2.0°C（下限 33.0°C），适配低温目标与保守原厂温控 */
	{
		int spoof_t = min_t(int, 380, READ_ONCE(g_active_cfg.target_temp) - 20);

		if (spoof_t < 330)
			spoof_t = 330;
		if (t <= spoof_t || t > 800)
			return 0;

		atomic_inc(&stat_calls);

		soc = atomic_read(&g_cached_soc);
		stop_s = READ_ONCE(g_active_cfg.stop_soc);

		if (stop_s < 100 && (soc >= stop_s || (READ_ONCE(sm_soc_latched) && soc > stop_s - 3)))
			return 0;

		regs->regs[0] = (unsigned long)spoof_t;
	}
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

static bool cpa_power_kp_ok;
static bool cpa_req_kp_ok;

static int cpa_power_pre(struct kprobe *p, struct pt_regs *regs)
{
	int pmode;
	int ptype;

	if (!READ_ONCE(enable))
		return 0;
	pmode = clamp(READ_ONCE(proto_mode), 0, 4);
	if (pmode == 0)
		return 0;
	ptype = (int)regs->regs[1];
	if (proto_is_blocked(pmode, ptype))
		regs->regs[2] = 0;
	return 0;
}

static int cpa_req_pre(struct kprobe *p, struct pt_regs *regs)
{
	int pmode;
	int ptype;

	if (!READ_ONCE(enable))
		return 0;
	pmode = clamp(READ_ONCE(proto_mode), 0, 4);
	ptype = (int)regs->regs[1];
	if (pmode != 0 && proto_is_blocked(pmode, ptype)) {
		regs->regs[1] = 0;
		return 0;
	}
	if (ptype == CPA_PROTO_UFCS)
		atomic_set(&g_puc_proto, PUC_PROTO_UFCS);
	else if (ptype == CPA_PROTO_PPS)
		atomic_set(&g_puc_proto, PUC_PROTO_PPS);
	return 0;
}

static struct kprobe cpa_power_kp = {
	.pre_handler = cpa_power_pre,
};

static struct kprobe cpa_req_kp = {
	.pre_handler = cpa_req_pre,
};

static struct kprobe vote_kp = {
	.symbol_name = "oplus_chg_v2:vote",
	.pre_handler = vote_pre,
};

static bool register_cands_kprobe(struct kprobe *kp, const char * const *cands, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		kp->symbol_name = cands[i];
		kp->addr = NULL;
		kp->flags = 0;
		if (register_kprobe(kp) == 0)
			return true;
	}
	return false;
}

static bool register_vote_kprobe(void)
{
	static const char * const cands[] = {
		"oplus_chg_v2:vote",
		"oplus_chg:vote",
		"vote",
	};
	return register_cands_kprobe(&vote_kp, cands, ARRAY_SIZE(cands));
}

static void register_cpa_kprobes(void)
{
	static const char * const pow_cands[] = {
		"oplus_chg_v2:oplus_cpa_protocol_set_power",
		"oplus_chg:oplus_cpa_protocol_set_power",
		"oplus_cpa_protocol_set_power",
	};
	static const char * const req_cands[] = {
		"oplus_chg_v2:oplus_cpa_request",
		"oplus_chg:oplus_cpa_request",
		"oplus_cpa_request",
	};

	if (register_cands_kprobe(&cpa_power_kp, pow_cands, ARRAY_SIZE(pow_cands)))
		cpa_power_kp_ok = true;
	if (register_cands_kprobe(&cpa_req_kp, req_cands, ARRAY_SIZE(req_cands)))
		cpa_req_kp_ok = true;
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

static void unregister_voocphy_kprobe(void)
{
	if (!voocphy_registered)
		return;
	unregister_kprobe(&voocphy_kp);
	voocphy_registered = false;
	WRITE_ONCE(voocphy_kp_ok, false);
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

	voocphy_registered = register_voocphy_kprobe();
	if (voocphy_registered)
		WRITE_ONCE(voocphy_kp_ok, true);
	if (register_kretprobe(&tz_krp) == 0)
		tz_kp_ok = true;
	if (register_vote_kprobe())
		vote_kp_ok = true;
	if (register_shell_kretprobe())
		shell_kp_ok = true;
	register_cpa_kprobes();

	if (!kp_ok && !puc_kp_ok && !READ_ONCE(voocphy_kp_ok) && !vote_kp_ok && !shell_kp_ok) {
		unregister_voocphy_kprobe();
		if (cpa_req_kp_ok) {
			unregister_kprobe(&cpa_req_kp);
			cpa_req_kp_ok = false;
		}
		if (cpa_power_kp_ok) {
			unregister_kprobe(&cpa_power_kp);
			cpa_power_kp_ok = false;
		}
		if (tz_kp_ok) {
			unregister_kretprobe(&tz_krp);
			tz_kp_ok = false;
		}
		pr_err("svooc_tune: no compatible charging probes found\n");
		return -ENOENT;
	}

	mutex_lock(&psy_poll_mutex);
	psy_poll_ready = true;
	if (READ_ONCE(enable))
		schedule_delayed_work(&psy_poll_dw, 0);
	mutex_unlock(&psy_poll_mutex);
	pr_info("svooc_tune: ready (enable=%d, ap_max=%d, cgcl=%d, puc=%d, voocphy=%d, vote=%d, shell=%d, cpa=%d/%d, proto=%d, led=%d, smart=%d, full=%d)\n",
		enable ? 1 : 0, READ_ONCE(ap_max_temp),
		kp_ok ? 1 : 0, puc_kp_ok ? 1 : 0, voocphy_kp_ok ? 1 : 0,
		vote_kp_ok ? 1 : 0, shell_kp_ok ? 1 : 0,
		cpa_power_kp_ok ? 1 : 0, cpa_req_kp_ok ? 1 : 0,
		clamp(READ_ONCE(proto_mode), 0, 4),
		bypass_led_on ? 1 : 0, bypass_smart_chg ? 1 : 0,
		bypass_full_limit ? 1 : 0);
	return 0;
}

static void __exit svooc_tune_exit(void)
{
	mutex_lock(&psy_poll_mutex);
	atomic_set(&g_unloading, 1);
	psy_poll_ready = false;
	WRITE_ONCE(enable, false);
	cancel_delayed_work_sync(&psy_poll_dw);
	mutex_unlock(&psy_poll_mutex);
	if (cpa_req_kp_ok) {
		unregister_kprobe(&cpa_req_kp);
		cpa_req_kp_ok = false;
	}
	if (cpa_power_kp_ok) {
		unregister_kprobe(&cpa_power_kp);
		cpa_power_kp_ok = false;
	}
	unregister_voocphy_kprobe();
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
	pr_info("svooc_tune: unloaded (calls=%d overrides=%d)\n",
		atomic_read(&stat_calls), atomic_read(&stat_overrides));
}

module_init(svooc_tune_init);
module_exit(svooc_tune_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Universal OPLUS SVOOC shell_temp probing ladder module");

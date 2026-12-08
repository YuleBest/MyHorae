/*
 * ko_probe.c - Pure userspace read-only ELF64 analyzer for OPLUS oplus_chg_v2.ko
 *
 * Runs during module installation (customize.sh) with ZERO kernel writes and ZERO insmod.
 * Uses dual-engine deduction:
 *   Engine 1: printk format string semantic anchor ("max_curr[", "batt_spec_curr[")
 *   Engine 2: 31-register ARM64 data-flow min() convergence tracker
 * Requires strict cross-verification between both engines (Fail-Closed).
 */
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef R_AARCH64_ADR_PREL_PG_HI21
#define R_AARCH64_ADR_PREL_PG_HI21 275
#endif
#ifndef R_AARCH64_ADD_ABS_LO12_NC
#define R_AARCH64_ADD_ABS_LO12_NC 277
#endif

struct elf_ctx {
	uint8_t *buf;
	size_t sz;
	const Elf64_Ehdr *eh;
	const Elf64_Shdr *sh;
	const Elf64_Sym *syms;
	size_t nsyms;
	const char *strtab;
	size_t strtab_sz;
};

static bool sec_bounds(const struct elf_ctx *e, uint16_t idx, size_t *off, size_t *sz)
{
	if (idx == 0 || idx >= e->eh->e_shnum)
		return false;
	const Elf64_Shdr *s = &e->sh[idx];
	if (s->sh_type == SHT_NOBITS)
		return false;
	if (s->sh_offset > e->sz || s->sh_size > e->sz - s->sh_offset)
		return false;
	*off = (size_t)s->sh_offset;
	*sz = (size_t)s->sh_size;
	return true;
}

static bool load_elf(const char *path, struct elf_ctx *e)
{
	struct stat st;
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;
	if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(Elf64_Ehdr) || st.st_size > 64 * 1024 * 1024) {
		close(fd);
		return false;
	}
	e->sz = (size_t)st.st_size;
	e->buf = malloc(e->sz);
	if (!e->buf) {
		close(fd);
		return false;
	}
	size_t got = 0;
	while (got < e->sz) {
		ssize_t n = read(fd, e->buf + got, e->sz - got);
		if (n <= 0) {
			free(e->buf);
			close(fd);
			return false;
		}
		got += (size_t)n;
	}
	close(fd);

	e->eh = (const Elf64_Ehdr *)e->buf;
	if (memcmp(e->eh->e_ident, ELFMAG, SELFMAG) != 0 ||
	    e->eh->e_ident[EI_CLASS] != ELFCLASS64 ||
	    e->eh->e_machine != EM_AARCH64) {
		free(e->buf);
		return false;
	}
	if (e->eh->e_shoff == 0 || e->eh->e_shentsize != sizeof(Elf64_Shdr) ||
	    e->eh->e_shoff > e->sz ||
	    (size_t)e->eh->e_shnum > (e->sz - e->eh->e_shoff) / sizeof(Elf64_Shdr)) {
		free(e->buf);
		return false;
	}
	e->sh = (const Elf64_Shdr *)(e->buf + e->eh->e_shoff);
	e->syms = NULL;
	e->nsyms = 0;
	e->strtab = NULL;
	e->strtab_sz = 0;

	for (uint16_t i = 0; i < e->eh->e_shnum; i++) {
		if (e->sh[i].sh_type == SHT_SYMTAB) {
			size_t soff, ssz, troff, trsz;
			if (sec_bounds(e, i, &soff, &ssz) &&
			    sec_bounds(e, (uint16_t)e->sh[i].sh_link, &troff, &trsz)) {
				e->syms = (const Elf64_Sym *)(e->buf + soff);
				e->nsyms = ssz / sizeof(Elf64_Sym);
				e->strtab = (const char *)(e->buf + troff);
				e->strtab_sz = trsz;
				break;
			}
		}
	}
	if (!e->syms || !e->strtab) {
		free(e->buf);
		return false;
	}
	return true;
}

static const Elf64_Sym *find_sym(const struct elf_ctx *e, const char *name)
{
	for (size_t i = 0; i < e->nsyms; i++) {
		uint32_t noff = e->syms[i].st_name;
		if (noff >= e->strtab_sz)
			continue;
		if (strcmp(e->strtab + noff, name) == 0 && e->syms[i].st_shndx != SHN_UNDEF)
			return &e->syms[i];
	}
	return NULL;
}

static const Elf64_Rela *find_rela_for_sec(const struct elf_ctx *e, uint16_t sec_idx, size_t *nrela)
{
	for (uint16_t i = 0; i < e->eh->e_shnum; i++) {
		if (e->sh[i].sh_type == SHT_RELA && e->sh[i].sh_info == sec_idx) {
			size_t off, sz;
			if (sec_bounds(e, i, &off, &sz)) {
				*nrela = sz / sizeof(Elf64_Rela);
				return (const Elf64_Rela *)(e->buf + off);
			}
		}
	}
	*nrela = 0;
	return NULL;
}

static const char *resolve_rodata_str(const struct elf_ctx *e, const Elf64_Rela *relas,
				      size_t nrela, uint64_t insn_sec_off)
{
	for (size_t i = 0; i < nrela; i++) {
		uint32_t type = (uint32_t)ELF64_R_TYPE(relas[i].r_info);
		if (relas[i].r_offset != insn_sec_off)
			continue;
		if (type != R_AARCH64_ADR_PREL_PG_HI21 && type != R_AARCH64_ADD_ABS_LO12_NC)
			continue;
		uint32_t sidx = (uint32_t)ELF64_R_SYM(relas[i].r_info);
		if (sidx >= e->nsyms)
			continue;
		const Elf64_Sym *sym = &e->syms[sidx];
		size_t toff, tsz;
		if (!sec_bounds(e, sym->st_shndx, &toff, &tsz))
			continue;
		int64_t pos = (int64_t)sym->st_value + relas[i].r_addend;
		if (pos < 0 || (size_t)pos >= tsz)
			continue;
		const char *s = (const char *)(e->buf + toff + (size_t)pos);
		/* Ensure NUL-terminated within 256 bytes */
		size_t rem = tsz - (size_t)pos;
		size_t maxc = rem < 256 ? rem : 256;
		if (memchr(s, '\0', maxc) != NULL)
			return s;
	}
	return NULL;
}

/* Count printf '%' specifiers before needle inside fmt */
static int fmt_arg_reg_for_key(const char *fmt, const char *key)
{
	const char *p = strstr(fmt, key);
	if (!p)
		return -1;
	int spec_idx = 0;
	for (const char *q = fmt; q < p; q++) {
		if (*q == '%') {
			if (q + 1 < p && q[1] == '%') {
				q++;
			} else {
				spec_idx++;
			}
		}
	}
	/* In ARM64 ABI, x0 is fmt, first specifier is x1/w1, so reg = 1 + spec_idx */
	return 1 + spec_idx;
}

struct off_set {
	int n;
	int offs[10];
};

static void oset_clear(struct off_set *s) { s->n = 0; }

static void oset_add(struct off_set *s, int off)
{
	for (int i = 0; i < s->n; i++)
		if (s->offs[i] == off)
			return;
	if (s->n < 10)
		s->offs[s->n++] = off;
}

static void oset_merge(struct off_set *dst, const struct off_set *a, const struct off_set *b)
{
	struct off_set tmp;
	oset_clear(&tmp);
	for (int i = 0; i < a->n; i++)
		oset_add(&tmp, a->offs[i]);
	for (int i = 0; i < b->n; i++)
		oset_add(&tmp, b->offs[i]);
	*dst = tmp;
}

static bool oset_has(const struct off_set *s, int off)
{
	for (int i = 0; i < s->n; i++)
		if (s->offs[i] == off)
			return true;
	return false;
}

static bool is_valid_off(int off)
{
	return off >= 0x40 && off <= 0x1000 && (off & 3) == 0;
}

struct vp_result {
	bool ok;
	const char *method;
	int off_max;
	int off_ap;
	int off_full;
	int off_temp;
	int off_spec;
	int off_expect;
};

static void analyze_voocphy(const struct elf_ctx *e, const Elf64_Sym *sym, struct vp_result *res)
{
	memset(res, 0, sizeof(*res));
	res->off_max = res->off_ap = res->off_full = res->off_temp = res->off_spec = res->off_expect = -1;
	res->method = "none";

	size_t soff, ssz;
	if (!sec_bounds(e, sym->st_shndx, &soff, &ssz))
		return;
	if (sym->st_value >= ssz)
		return;
	size_t avail = ssz - (size_t)sym->st_value;
	size_t fsz = sym->st_size > 0 && sym->st_size <= avail ? (size_t)sym->st_size : avail;
	size_t ninsns = fsz / 4;
	if (ninsns > 512)
		ninsns = 512;
	if (ninsns < 16)
		return;

	const uint32_t *w = (const uint32_t *)(e->buf + soff + (size_t)sym->st_value);
	size_t nrela = 0;
	const Elf64_Rela *relas = find_rela_for_sec(e, sym->st_shndx, &nrela);

	/* Track chip base registers (x0 + mov xD, xM) */
	uint32_t base_mask = 1u << 0;
	for (size_t i = 0; i < ninsns && i < 32; i++) {
		if ((w[i] & 0xFFE0FFE0u) == 0xAA0003E0u) {
			uint32_t rm = (w[i] >> 16) & 0x1Fu;
			uint32_t rd = w[i] & 0x1Fu;
			if (rd < 31 && rm < 31 && (base_mask & (1u << rm)))
				base_mask |= (1u << rd);
		}
	}

	/* ---- Engine 1: printk format string semantic deduction ---- */
	int e1_max = -1, e1_ap = -1, e1_temp = -1, e1_full = -1, e1_spec = -1;
	bool e1_has_full_str = false;
	const char *reg_str[31];
	int reg_ldr_off[31];
	memset(reg_str, 0, sizeof(reg_str));
	for (int r = 0; r < 31; r++)
		reg_ldr_off[r] = -1;

	for (size_t i = 0; i < ninsns; i++) {
		uint32_t insn = w[i];
		uint64_t ioff = sym->st_value + i * 4;

		/* adrp xR or add xR, xR, #lo12 */
		if ((insn & 0x9F000000u) == 0x90000000u || (insn & 0xFFC00000u) == 0x91000000u) {
			uint32_t rd = insn & 0x1Fu;
			const char *s = resolve_rodata_str(e, relas, nrela, ioff);
			if (rd < 31 && s)
				reg_str[rd] = s;
		}
		/* ldr wT, [base, #off] */
		if ((insn & 0xFFC00000u) == 0xB9400000u) {
			uint32_t rn = (insn >> 5) & 0x1Fu;
			uint32_t rt = insn & 0x1Fu;
			int off = (int)(((insn >> 10) & 0xFFFu) * 4);
			if (rt < 31) {
				if ((base_mask & (1u << rn)) && is_valid_off(off))
					reg_ldr_off[rt] = off;
				else
					reg_ldr_off[rt] = -1;
			}
		}
		/* mov wD, wM */
		if ((insn & 0xFFE0FFE0u) == 0x2A0003E0u) {
			uint32_t rm = (insn >> 16) & 0x1Fu;
			uint32_t rd = insn & 0x1Fu;
			if (rd < 31 && rm < 31)
				reg_ldr_off[rd] = reg_ldr_off[rm];
		}
		/* bl _printk */
		if ((insn & 0xFC000000u) == 0x94000000u) {
			const char *fmt = reg_str[0];
			if (fmt) {
				if (strstr(fmt, "max_curr[") && strstr(fmt, "ap_curr[") && strstr(fmt, "temp_curr[")) {
					int rm = fmt_arg_reg_for_key(fmt, "max_curr[");
					int ra = fmt_arg_reg_for_key(fmt, "ap_curr[");
					int rt = fmt_arg_reg_for_key(fmt, "temp_curr[");
					int rf = fmt_arg_reg_for_key(fmt, "full_limit[");
					if (rm >= 1 && rm <= 7) e1_max = reg_ldr_off[rm];
					if (ra >= 1 && ra <= 7) e1_ap = reg_ldr_off[ra];
					if (rt >= 1 && rt <= 7) e1_temp = reg_ldr_off[rt];
					if (rf >= 1 && rf <= 7) {
						e1_has_full_str = true;
						e1_full = reg_ldr_off[rf];
					}
				} else if (strstr(fmt, "batt_spec_curr[")) {
					int rs = fmt_arg_reg_for_key(fmt, "batt_spec_curr[");
					if (rs >= 1 && rs <= 7 && reg_ldr_off[rs] >= 0) {
						e1_spec = reg_ldr_off[rs];
					} else if (rs >= 1 && rs <= 7) {
						/* Cold path may reload w2 right after bl _printk */
						for (size_t k = i + 1; k < i + 5 && k < ninsns; k++) {
							if ((w[k] & 0xFFC00000u) == 0xB9400000u) {
								uint32_t rn = (w[k] >> 5) & 0x1Fu;
								uint32_t rt = w[k] & 0x1Fu;
								int off = (int)(((w[k] >> 10) & 0xFFFu) * 4);
								if ((base_mask & (1u << rn)) && (int)rt == rs && is_valid_off(off)) {
									e1_spec = off;
									break;
								}
							}
						}
					}
				}
			}
			/* Reset caller-saved x0..x7 after bl */
			for (int r = 0; r <= 7; r++) {
				reg_str[r] = NULL;
				reg_ldr_off[r] = -1;
			}
		}
	}

	/* ---- Engine 2: 31-register data-flow min() convergence ---- */
	struct off_set srcs[31];
	for (int r = 0; r < 31; r++)
		oset_clear(&srcs[r]);

	struct off_set s_min;
	oset_clear(&s_min);
	int e2_expect = -1, e2_spec = -1;
	size_t expect_idx = 0;

	for (size_t i = 0; i < ninsns && i < 160; i++) {
		uint32_t insn = w[i];

		/* ldr wT, [base, #off] */
		if ((insn & 0xFFC00000u) == 0xB9400000u) {
			uint32_t rn = (insn >> 5) & 0x1Fu;
			uint32_t rt = insn & 0x1Fu;
			int off = (int)(((insn >> 10) & 0xFFFu) * 4);
			if (rt < 31) {
				oset_clear(&srcs[rt]);
				if ((base_mask & (1u << rn)) && is_valid_off(off))
					oset_add(&srcs[rt], off);
			}
			continue;
		}
		/* mov wD, wM */
		if ((insn & 0xFFE0FFE0u) == 0x2A0003E0u) {
			uint32_t rm = (insn >> 16) & 0x1Fu;
			uint32_t rd = insn & 0x1Fu;
			if (rd < 31 && rm < 31)
				srcs[rd] = srcs[rm];
			continue;
		}
		/* csel wD, wN, wM, cond (all standard conditions including lo/ls/eq/ne for full_limit!=0) */
		if ((insn & 0xFFE00C00u) == 0x1A800000u) {
			uint32_t cond = (insn >> 12) & 0xFu;
			uint32_t rd = insn & 0x1Fu;
			uint32_t rn = (insn >> 5) & 0x1Fu;
			uint32_t rm = (insn >> 16) & 0x1Fu;
			if (rd < 31 && rn < 31 && rm < 31 && cond <= 0xDu) {
				oset_merge(&srcs[rd], &srcs[rn], &srcs[rm]);
			}
			continue;
		}
		/* str wT, [base, #off_expect] */
		if ((insn & 0xFFC00000u) == 0xB9000000u) {
			uint32_t rn = (insn >> 5) & 0x1Fu;
			uint32_t rt = insn & 0x1Fu;
			int off = (int)(((insn >> 10) & 0xFFFu) * 4);
			if (e2_expect < 0 && rt < 31 && (base_mask & (1u << rn)) &&
			    is_valid_off(off) && srcs[rt].n >= 3 && !oset_has(&srcs[rt], off)) {
				s_min = srcs[rt];
				e2_expect = off;
				expect_idx = i;
				break;
			}
		}
	}

	if (e2_expect >= 0) {
		for (size_t k = expect_idx + 1; k < expect_idx + 32 && k + 1 < ninsns; k++) {
			if ((w[k] & 0xFFC00000u) == 0xB9400000u &&
			    (w[k + 1] & 0xFF000000u) == 0x34000000u) {
				uint32_t rn = (w[k] >> 5) & 0x1Fu;
				uint32_t rt = w[k] & 0x1Fu;
				int off = (int)(((w[k] >> 10) & 0xFFFu) * 4);
				if ((base_mask & (1u << rn)) && (w[k + 1] & 0x1Fu) == rt &&
				    is_valid_off(off) && !oset_has(&s_min, off) && off != e2_expect) {
					e2_spec = off;
					break;
				}
			}
		}
	}

	/* ---- Four-Layer Cross-Check Gate ---- */
	bool e1_ok = (is_valid_off(e1_max) && is_valid_off(e1_ap) && is_valid_off(e1_temp) &&
		      (!e1_has_full_str || is_valid_off(e1_full)));
	int final_spec = -1;
	if (e1_spec >= 0 && e2_spec >= 0) {
		if (e1_spec != e2_spec)
			return; /* Engine 1 & Engine 2 disagree on off_spec -> Fail-Closed! */
		final_spec = e1_spec;
	} else if (e2_spec >= 0) {
		final_spec = e2_spec;
	} else if (e1_spec >= 0) {
		final_spec = e1_spec;
	}

	if (e1_ok && e2_expect >= 0 && final_spec >= 0) {
		/* Cross-verify every Engine 1 offset is actually part of Engine 2 min() convergence */
		if (!oset_has(&s_min, e1_max) || !oset_has(&s_min, e1_ap) || !oset_has(&s_min, e1_temp))
			return;
		if (e1_has_full_str && !oset_has(&s_min, e1_full))
			return;
		/* Distinctness check */
		if (e1_max == e1_ap || e1_max == e1_temp || e1_ap == e1_temp ||
		    final_spec == e1_max || final_spec == e1_ap || final_spec == e1_temp ||
		    final_spec == e2_expect || e2_expect == e1_max || e2_expect == e1_ap || e2_expect == e1_temp)
			return;
		if (e1_full >= 0 && (e1_full == e1_max || e1_full == e1_ap || e1_full == e1_temp ||
				     e1_full == final_spec || e1_full == e2_expect))
			return;

		res->ok = true;
		res->method = "dual_verified";
		res->off_max = e1_max;
		res->off_ap = e1_ap;
		res->off_full = e1_full;
		res->off_temp = e1_temp;
		res->off_spec = final_spec;
		res->off_expect = e2_expect;
		return;
	}

	/* Fallback: if OEM stripped printk strings (e1_max < 0), allow Engine 2 when exact 3/4 min() + spec */
	if (!e1_ok && e1_max < 0 && e2_expect >= 0 && e2_spec >= 0 && (s_min.n == 3 || s_min.n == 4)) {
		res->ok = true;
		res->method = "dataflow_only";
		res->off_max = s_min.offs[0];
		res->off_ap = s_min.offs[1];
		res->off_full = (s_min.n == 4) ? s_min.offs[2] : -1;
		res->off_temp = (s_min.n == 4) ? s_min.offs[3] : s_min.offs[2];
		res->off_spec = e2_spec;
		res->off_expect = e2_expect;
	}
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "Usage: %s <path_to_oplus_chg_v2.ko>\n", argv[0]);
		return 2;
	}
	const char *path = argv[1];
	struct elf_ctx e;
	if (!load_elf(path, &e)) {
		printf("KO_PATH=%s\nMANIFEST_PASS=0\nERR=elf_load_failed\n", path);
		return 1;
	}

	const Elf64_Sym *s_vp = find_sym(&e, "oplus_voocphy_set_fastchg_current");
	const Elf64_Sym *s_cgcl = find_sym(&e, "cgcl_strategy_get_data");
	if (!s_cgcl) s_cgcl = find_sym(&e, "cgcl_strategy_register");
	const Elf64_Sym *s_puc = find_sym(&e, "puc2_strategy_get_data");
	if (!s_puc) s_puc = find_sym(&e, "puc2_strategy_register");
	if (!s_puc) s_puc = find_sym(&e, "puc_strategy_register");
	const Elf64_Sym *s_vote = find_sym(&e, "vote");
	const Elf64_Sym *s_shell = find_sym(&e, "oplus_chglib_get_shell_temp");

	struct vp_result vp;
	memset(&vp, 0, sizeof(vp));
	vp.off_max = vp.off_ap = vp.off_full = vp.off_temp = vp.off_spec = vp.off_expect = -1;
	vp.method = "none";
	if (s_vp)
		analyze_voocphy(&e, s_vp, &vp);

	int cgcl_ok = s_cgcl ? 1 : 0;
	int puc_ok = s_puc ? 1 : 0;
	int vote_ok = s_vote ? 1 : 0;
	int shell_ok = s_shell ? 1 : 0;
	int pass = ((vp.ok || cgcl_ok) && vote_ok) ? 1 : 0;

	printf("KO_PATH=%s\n", path);
	printf("VOOCPHY_OK=%d\n", vp.ok ? 1 : 0);
	printf("VOOCPHY_METHOD=%s\n", vp.method);
	if (vp.ok) {
		printf("VOOCPHY_OFFSETS=max=0x%x,ap=0x%x,full=%s%x,temp=0x%x,spec=0x%x,expect=0x%x\n",
		       vp.off_max, vp.off_ap,
		       vp.off_full < 0 ? "-" : "0x", vp.off_full < 0 ? 1 : vp.off_full,
		       vp.off_temp, vp.off_spec, vp.off_expect);
	}
	printf("CGCL_OK=%d\n", cgcl_ok);
	printf("PUC_OK=%d\n", puc_ok);
	printf("VOTE_OK=%d\n", vote_ok);
	printf("SHELL_OK=%d\n", shell_ok);
	printf("MANIFEST_PASS=%d\n", pass);

	free(e.buf);
	return pass ? 0 : 1;
}

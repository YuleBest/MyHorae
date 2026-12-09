#![allow(non_camel_case_types)]

use std::ffi::{c_char, c_int, c_uint, c_void, CStr};
use std::fs::File;
use std::io::{BufRead, BufReader};
use std::sync::atomic::{AtomicUsize, Ordering};

const REDIRECT_RULES: &[(&[u8], &[u8])] = &[
    (b"/odm/firmware/fastchg/", b"/data/adb/horae_policy/curves/"),
    (b"/vendor/etc/thermal/", b"/data/vendor/thermal/custom/"),
];

const F_OK: c_int = 0;
const O_CREAT: c_int = 0o100;
const PROT_READ: c_int = 1;
const PROT_WRITE: c_int = 2;
const DT_NULL: i64 = 0;
const DT_PLTRELSZ: i64 = 2;
const DT_STRTAB: i64 = 5;
const DT_SYMTAB: i64 = 6;
const DT_JMPREL: i64 = 23;
const PT_LOAD: u32 = 1;
const PT_DYNAMIC: u32 = 2;
const R_AARCH64_JUMP_SLOT: u64 = 1026;

static ORIG_OPEN: AtomicUsize = AtomicUsize::new(0);
static ORIG_OPEN_2: AtomicUsize = AtomicUsize::new(0);
static ORIG_OPENAT: AtomicUsize = AtomicUsize::new(0);
static ORIG_FOPEN: AtomicUsize = AtomicUsize::new(0);
static ORIG_ACCESS: AtomicUsize = AtomicUsize::new(0);
static ORIG_STAT: AtomicUsize = AtomicUsize::new(0);
static ORIG_FILEBUF_OPEN: AtomicUsize = AtomicUsize::new(0);

extern "C" {
    fn mprotect(addr: *mut c_void, len: usize, prot: c_int) -> c_int;
    fn sysconf(name: c_int) -> isize;
    fn open(pathname: *const c_char, flags: c_int, ...) -> c_int;
    fn __open_2(pathname: *const c_char, flags: c_int) -> c_int;
    fn openat(dirfd: c_int, pathname: *const c_char, flags: c_int, ...) -> c_int;
    fn fopen(pathname: *const c_char, mode: *const c_char) -> *mut c_void;
    fn access(pathname: *const c_char, mode: c_int) -> c_int;
    fn stat(pathname: *const c_char, statbuf: *mut c_void) -> c_int;
}

const _SC_PAGESIZE: c_int = 39;

/// Map `/odm/firmware/fastchg/.../<basename>` -> `/data/oplus_lib/<basename>`
/// and `/vendor/etc/thermal/.../<basename>` -> `/data/vendor/thermal/custom/<basename>` if present.
fn resolve_path<'a>(pathname: *const c_char, buf: &'a mut [u8; 512]) -> *const c_char {
    if pathname.is_null() {
        return pathname;
    }
    let c_str = unsafe { CStr::from_ptr(pathname) };
    let bytes = c_str.to_bytes();
    let dst_prefix = match REDIRECT_RULES
        .iter()
        .find(|(src, _)| bytes.starts_with(src))
    {
        Some((_, dst)) => *dst,
        None => return pathname,
    };
    let basename = match bytes.iter().rposition(|&b| b == b'/') {
        Some(pos) => &bytes[pos + 1..],
        None => return pathname,
    };
    if basename.is_empty() || dst_prefix.len() + basename.len() + 1 > buf.len() {
        return pathname;
    }
    buf[..dst_prefix.len()].copy_from_slice(dst_prefix);
    buf[dst_prefix.len()..dst_prefix.len() + basename.len()].copy_from_slice(basename);
    buf[dst_prefix.len() + basename.len()] = 0;

    let mapped_ptr = buf.as_ptr() as *const c_char;
    let orig_access_addr = ORIG_ACCESS.load(Ordering::Relaxed);
    let exists = if orig_access_addr != 0 {
        let f: extern "C" fn(*const c_char, c_int) -> c_int =
            unsafe { std::mem::transmute(orig_access_addr) };
        f(mapped_ptr, F_OK) == 0
    } else {
        unsafe { access(mapped_ptr, F_OK) == 0 }
    };

    if exists {
        mapped_ptr
    } else {
        pathname
    }
}

extern "C" fn hook_open(pathname: *const c_char, flags: c_int, mode: c_uint) -> c_int {
    let mut buf = [0u8; 512];
    let target = resolve_path(pathname, &mut buf);
    let addr = ORIG_OPEN.load(Ordering::Relaxed);
    if addr != 0 {
        let f: extern "C" fn(*const c_char, c_int, c_uint) -> c_int =
            unsafe { std::mem::transmute(addr) };
        if (flags & O_CREAT) != 0 {
            f(target, flags, mode)
        } else {
            f(target, flags, 0)
        }
    } else {
        unsafe { open(target, flags, mode) }
    }
}

extern "C" fn hook_open_2(pathname: *const c_char, flags: c_int) -> c_int {
    let mut buf = [0u8; 512];
    let target = resolve_path(pathname, &mut buf);
    let addr = ORIG_OPEN_2.load(Ordering::Relaxed);
    if addr != 0 {
        let f: extern "C" fn(*const c_char, c_int) -> c_int =
            unsafe { std::mem::transmute(addr) };
        f(target, flags)
    } else {
        unsafe { __open_2(target, flags) }
    }
}

extern "C" fn hook_openat(
    dirfd: c_int,
    pathname: *const c_char,
    flags: c_int,
    mode: c_uint,
) -> c_int {
    let mut buf = [0u8; 512];
    let target = resolve_path(pathname, &mut buf);
    let addr = ORIG_OPENAT.load(Ordering::Relaxed);
    if addr != 0 {
        let f: extern "C" fn(c_int, *const c_char, c_int, c_uint) -> c_int =
            unsafe { std::mem::transmute(addr) };
        f(dirfd, target, flags, mode)
    } else {
        unsafe { openat(dirfd, target, flags, mode) }
    }
}

extern "C" fn hook_fopen(pathname: *const c_char, mode: *const c_char) -> *mut c_void {
    let mut buf = [0u8; 512];
    let target = resolve_path(pathname, &mut buf);
    let addr = ORIG_FOPEN.load(Ordering::Relaxed);
    if addr != 0 {
        let f: extern "C" fn(*const c_char, *const c_char) -> *mut c_void =
            unsafe { std::mem::transmute(addr) };
        f(target, mode)
    } else {
        unsafe { fopen(target, mode) }
    }
}

extern "C" fn hook_access(pathname: *const c_char, mode: c_int) -> c_int {
    let mut buf = [0u8; 512];
    let target = resolve_path(pathname, &mut buf);
    let addr = ORIG_ACCESS.load(Ordering::Relaxed);
    if addr != 0 {
        let f: extern "C" fn(*const c_char, c_int) -> c_int =
            unsafe { std::mem::transmute(addr) };
        f(target, mode)
    } else {
        unsafe { access(target, mode) }
    }
}

extern "C" fn hook_stat(pathname: *const c_char, statbuf: *mut c_void) -> c_int {
    let mut buf = [0u8; 512];
    let target = resolve_path(pathname, &mut buf);
    let addr = ORIG_STAT.load(Ordering::Relaxed);
    if addr != 0 {
        let f: extern "C" fn(*const c_char, *mut c_void) -> c_int =
            unsafe { std::mem::transmute(addr) };
        f(target, statbuf)
    } else {
        unsafe { stat(target, statbuf) }
    }
}

extern "C" fn hook_filebuf_open(
    this: *mut c_void,
    pathname: *const c_char,
    mode: u32,
) -> *mut c_void {
    let mut buf = [0u8; 512];
    let target = resolve_path(pathname, &mut buf);
    let addr = ORIG_FILEBUF_OPEN.load(Ordering::Relaxed);
    if addr != 0 {
        let f: extern "C" fn(*mut c_void, *const c_char, u32) -> *mut c_void =
            unsafe { std::mem::transmute(addr) };
        f(this, target, mode)
    } else {
        std::ptr::null_mut()
    }
}

#[repr(C)]
struct Elf64Ehdr {
    e_ident: [u8; 16],
    e_type: u16,
    e_machine: u16,
    e_version: u32,
    e_entry: u64,
    e_phoff: u64,
    e_shoff: u64,
    e_flags: u32,
    e_ehsize: u16,
    e_phentsize: u16,
    e_phnum: u16,
    e_shentsize: u16,
    e_shnum: u16,
    e_shstrndx: u16,
}

#[repr(C)]
struct Elf64Phdr {
    p_type: u32,
    p_flags: u32,
    p_offset: u64,
    p_vaddr: u64,
    p_paddr: u64,
    p_filesz: u64,
    p_memsz: u64,
    p_align: u64,
}

#[repr(C)]
struct Elf64Dyn {
    d_tag: i64,
    d_val: u64,
}

#[repr(C)]
struct Elf64Sym {
    st_name: u32,
    st_info: u8,
    st_other: u8,
    st_shndx: u16,
    st_value: u64,
    st_size: u64,
}

#[repr(C)]
struct Elf64Rela {
    r_offset: u64,
    r_info: u64,
    r_addend: i64,
}

fn find_page_prot(addr: usize) -> Option<c_int> {
    let file = File::open("/proc/self/maps").ok()?;
    let reader = BufReader::new(file);
    for line in reader.lines().map_while(Result::ok) {
        let mut parts = line.split_whitespace();
        let (Some(range), Some(perms)) = (parts.next(), parts.next()) else {
            continue;
        };
        let mut bounds = range.split('-');
        let (Some(s_hex), Some(e_hex)) = (bounds.next(), bounds.next()) else {
            continue;
        };
        let (Ok(start), Ok(end)) = (
            usize::from_str_radix(s_hex, 16),
            usize::from_str_radix(e_hex, 16),
        ) else {
            continue;
        };
        if addr >= start && addr < end {
            let mut prot = 0;
            if perms.as_bytes().first() == Some(&b'r') {
                prot |= PROT_READ;
            }
            if perms.as_bytes().get(1) == Some(&b'w') {
                prot |= PROT_WRITE;
            }
            return Some(prot);
        }
    }
    None
}

fn find_exe_base() -> Option<usize> {
    let exe_path = std::fs::read_link("/proc/self/exe")
        .ok()
        .map(|p| p.to_string_lossy().into_owned());
    let file = File::open("/proc/self/maps").ok()?;
    let reader = BufReader::new(file);
    for line in reader.lines().map_while(Result::ok) {
        let matched = match &exe_path {
            Some(p) => line.contains(p.as_str()),
            None => {
                (line.contains("vendor.oplus.hardware.charger") && line.contains("service"))
                    || line.contains("/thermal_core")
            }
        };
        if matched {
            let Some(addr_hex) = line.split('-').next() else {
                continue;
            };
            if let Ok(base) = usize::from_str_radix(addr_hex, 16) {
                return Some(base);
            }
        }
    }
    None
}

unsafe fn patch_got(base: usize) {
    let ehdr = &*(base as *const Elf64Ehdr);
    if &ehdr.e_ident[0..4] != b"\x7fELF" {
        return;
    }

    let phdrs = std::slice::from_raw_parts(
        (base + ehdr.e_phoff as usize) as *const Elf64Phdr,
        ehdr.e_phnum as usize,
    );

    let mut min_vaddr = u64::MAX;
    let mut dyn_vaddr = 0u64;
    for ph in phdrs {
        if ph.p_type == PT_LOAD && ph.p_vaddr < min_vaddr {
            min_vaddr = ph.p_vaddr;
        } else if ph.p_type == PT_DYNAMIC {
            dyn_vaddr = ph.p_vaddr;
        }
    }
    if dyn_vaddr == 0 || min_vaddr == u64::MAX {
        return;
    }
    let load_bias = base.wrapping_sub(min_vaddr as usize);
    let mut dyn_ptr = load_bias.wrapping_add(dyn_vaddr as usize) as *const Elf64Dyn;

    let mut jmprel = 0usize;
    let mut pltrelsz = 0usize;
    let mut symtab = 0usize;
    let mut strtab = 0usize;

    loop {
        let d = &*dyn_ptr;
        if d.d_tag == DT_NULL {
            break;
        }
        match d.d_tag {
            DT_JMPREL => jmprel = load_bias.wrapping_add(d.d_val as usize),
            DT_PLTRELSZ => pltrelsz = d.d_val as usize,
            DT_SYMTAB => symtab = load_bias.wrapping_add(d.d_val as usize),
            DT_STRTAB => strtab = load_bias.wrapping_add(d.d_val as usize),
            _ => {}
        }
        dyn_ptr = dyn_ptr.add(1);
    }

    if jmprel == 0 || pltrelsz == 0 || symtab == 0 || strtab == 0 {
        return;
    }

    let page_size = sysconf(_SC_PAGESIZE).max(4096) as usize;
    let count = pltrelsz / std::mem::size_of::<Elf64Rela>();
    let relas = std::slice::from_raw_parts(jmprel as *const Elf64Rela, count);

    for rela in relas {
        let r_type = rela.r_info & 0xffff_ffff;
        if r_type != R_AARCH64_JUMP_SLOT {
            continue;
        }
        let sym_idx = (rela.r_info >> 32) as usize;
        let sym = &*(symtab as *const Elf64Sym).add(sym_idx);
        let name_ptr = (strtab + sym.st_name as usize) as *const c_char;
        let name = CStr::from_ptr(name_ptr).to_bytes();

        let (slot_storage, replacement): (&AtomicUsize, usize) = match name {
            b"open" => (&ORIG_OPEN, hook_open as *const () as usize),
            b"__open_2" => (&ORIG_OPEN_2, hook_open_2 as *const () as usize),
            b"openat" => (&ORIG_OPENAT, hook_openat as *const () as usize),
            b"fopen" => (&ORIG_FOPEN, hook_fopen as *const () as usize),
            b"access" => (&ORIG_ACCESS, hook_access as *const () as usize),
            b"stat" => (&ORIG_STAT, hook_stat as *const () as usize),
            b"_ZNSt3__113basic_filebufIcNS_11char_traitsIcEEE4openEPKcj" => (
                &ORIG_FILEBUF_OPEN,
                hook_filebuf_open as *const () as usize,
            ),
            _ => continue,
        };

        let got_entry = load_bias.wrapping_add(rela.r_offset as usize) as *mut usize;
        let page_start = (got_entry as usize) & !(page_size - 1);
        let orig_prot = find_page_prot(page_start).unwrap_or(PROT_READ | PROT_WRITE);
        let need_mprotect = (orig_prot & PROT_WRITE) == 0;
        if !need_mprotect
            || mprotect(page_start as *mut c_void, page_size, PROT_READ | PROT_WRITE) == 0
        {
            let orig = *got_entry;
            if orig != replacement {
                slot_storage.store(orig, Ordering::Relaxed);
                *got_entry = replacement;
            }
            if need_mprotect {
                let _ = mprotect(page_start as *mut c_void, page_size, orig_prot);
            }
        }
    }
}

#[no_mangle]
pub extern "C" fn chg_hook_init() {
    if let Some(base) = find_exe_base() {
        unsafe { patch_got(base) };
    }
}

#[link_section = ".init_array"]
#[used]
static INIT_ARRAY: extern "C" fn() = chg_hook_init;

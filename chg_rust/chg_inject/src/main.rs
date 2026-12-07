#![allow(non_camel_case_types)]

use std::env;
use std::ffi::{c_char, c_int, c_long, c_void, CString};
use std::fs::{self, File};
use std::io::{BufRead, BufReader, Write};
use std::path::Path;

const FALLBACK_SO_PATH: &str = "/data/adb/modules/horae_policy/tools/libchg_hook.so";

fn default_so_path() -> String {
    if let Ok(exe) = env::current_exe() {
        if let Some(dir) = exe.parent() {
            let candidate = dir.join("libchg_hook.so");
            if candidate.exists() {
                return candidate.to_string_lossy().into_owned();
            }
        }
    }
    FALLBACK_SO_PATH.to_string()
}

fn is_charger_service(cmd: &str) -> bool {
    cmd.contains("vendor.oplus.hardware.charger") && cmd.ends_with("service")
}

const PTRACE_PEEKDATA: c_int = 2;
const PTRACE_POKEDATA: c_int = 5;
const PTRACE_CONT: c_int = 7;
const PTRACE_ATTACH: c_int = 16;
const PTRACE_DETACH: c_int = 17;
const PTRACE_GETREGSET: c_int = 0x4204;
const PTRACE_SETREGSET: c_int = 0x4205;
const NT_PRSTATUS: c_int = 1;

const WUNTRACED: c_int = 2;
const RTLD_NOW: u64 = 2;
const ANDROID_DLEXT_USE_LIBRARY_FD: u64 = 0x10;
const PROT_READ: u64 = 1;
const PROT_WRITE: u64 = 2;
const MAP_PRIVATE: u64 = 0x02;
const MAP_ANONYMOUS: u64 = 0x20;

#[repr(C)]
#[derive(Clone, Copy)]
struct UserPtRegs {
    regs: [u64; 31],
    sp: u64,
    pc: u64,
    pstate: u64,
}

#[repr(C)]
struct IoVec {
    iov_base: *mut c_void,
    iov_len: usize,
}

#[repr(C)]
struct AndroidDlextInfo {
    flags: u64,
    reserved_addr: u64,
    reserved_size: u64,
    relro_fd: i32,
    library_fd: i32,
    library_fd_offset: i64,
    library_namespace: u64,
}

extern "C" {
    fn ptrace(request: c_int, pid: c_int, addr: *mut c_void, data: *mut c_void) -> c_long;
    fn waitpid(pid: c_int, status: *mut c_int, options: c_int) -> c_int;
    fn dlopen(filename: *const c_char, flag: c_int) -> *mut c_void;
    fn dlsym(handle: *mut c_void, symbol: *const c_char) -> *mut c_void;
}

fn wifstopped(status: c_int) -> bool {
    (status & 0xff) == 0x7f
}

fn wstopsig(status: c_int) -> c_int {
    (status >> 8) & 0xff
}

fn find_target_pid(pattern: Option<&str>) -> Option<(i32, String)> {
    let entries = fs::read_dir("/proc").ok()?;
    for entry in entries.flatten() {
        let fname = entry.file_name();
        let pid_str = fname.to_string_lossy();
        let Ok(pid) = pid_str.parse::<i32>() else {
            continue;
        };
        let cmdline_path = format!("/proc/{}/cmdline", pid);
        if let Ok(bytes) = fs::read(cmdline_path) {
            let cmd = bytes.split(|&b| b == 0).next().unwrap_or(&[]);
            if let Ok(s) = std::str::from_utf8(cmd) {
                let matched = match pattern {
                    Some(pat) => s.ends_with(pat) || s.contains(pat),
                    None => is_charger_service(s),
                };
                if matched {
                    let proc_name = Path::new(s)
                        .file_name()
                        .map(|n| n.to_string_lossy().into_owned())
                        .unwrap_or_else(|| s.to_string());
                    return Some((pid, proc_name));
                }
            }
        }
    }
    None
}

fn find_lib_base(pid: i32, substr: &str) -> Option<u64> {
    let maps_path = if pid == 0 {
        "/proc/self/maps".to_string()
    } else {
        format!("/proc/{}/maps", pid)
    };
    let file = File::open(maps_path).ok()?;
    let reader = BufReader::new(file);
    for line in reader.lines().map_while(Result::ok) {
        if line.contains(substr) {
            let addr_hex = line.split('-').next()?;
            return u64::from_str_radix(addr_hex, 16).ok();
        }
    }
    None
}

fn is_already_injected(pid: i32) -> bool {
    let maps_path = format!("/proc/{}/maps", pid);
    if let Ok(content) = fs::read_to_string(maps_path) {
        return content.contains("chg_hook");
    }
    false
}

fn resolve_remote_sym(pid: i32, lib_substr: &str, lib_path: &str, sym: &str) -> Result<u64, String> {
    let local_base = find_lib_base(0, lib_substr)
        .ok_or_else(|| format!("local base not found for {}", lib_substr))?;
    let remote_base = find_lib_base(pid, lib_substr)
        .ok_or_else(|| format!("remote base not found for {}", lib_substr))?;

    let c_lib = CString::new(lib_path).map_err(|e| format!("invalid lib path: {}", e))?;
    let c_sym = CString::new(sym).map_err(|e| format!("invalid sym name: {}", e))?;
    // SAFETY: c_lib and c_sym are valid NUL-terminated C strings.
    let handle = unsafe { dlopen(c_lib.as_ptr(), RTLD_NOW as c_int) };
    if handle.is_null() {
        return Err(format!("dlopen failed for {}", lib_path));
    }
    // SAFETY: handle is a non-null library handle from dlopen; c_sym is NUL-terminated.
    let addr = unsafe { dlsym(handle, c_sym.as_ptr()) } as u64;
    if addr == 0 {
        return Err(format!("dlsym failed for {}", sym));
    }
    Ok(remote_base + (addr - local_base))
}

fn get_regs(pid: i32) -> Result<UserPtRegs, String> {
    let mut regs = UserPtRegs {
        regs: [0; 31],
        sp: 0,
        pc: 0,
        pstate: 0,
    };
    let mut iov = IoVec {
        iov_base: &mut regs as *mut _ as *mut c_void,
        iov_len: std::mem::size_of::<UserPtRegs>(),
    };
    let ret = unsafe {
        ptrace(
            PTRACE_GETREGSET,
            pid,
            NT_PRSTATUS as usize as *mut c_void,
            &mut iov as *mut _ as *mut c_void,
        )
    };
    if ret != 0 {
        return Err(format!("PTRACE_GETREGSET failed: {}", std::io::Error::last_os_error()));
    }
    Ok(regs)
}

fn set_regs(pid: i32, regs: &UserPtRegs) -> Result<(), String> {
    let mut regs_copy = *regs;
    let mut iov = IoVec {
        iov_base: &mut regs_copy as *mut _ as *mut c_void,
        iov_len: std::mem::size_of::<UserPtRegs>(),
    };
    let ret = unsafe {
        ptrace(
            PTRACE_SETREGSET,
            pid,
            NT_PRSTATUS as usize as *mut c_void,
            &mut iov as *mut _ as *mut c_void,
        )
    };
    if ret != 0 {
        return Err(format!("PTRACE_SETREGSET failed: {}", std::io::Error::last_os_error()));
    }
    Ok(())
}

fn read_remote_cstr(pid: i32, addr: u64) -> String {
    let mut bytes = Vec::new();
    let mut off = 0u64;
    while off < 256 {
        let val = unsafe { ptrace(PTRACE_PEEKDATA, pid, (addr + off) as *mut c_void, std::ptr::null_mut()) };
        let chunk = val.to_ne_bytes();
        for &b in &chunk {
            if b == 0 {
                return String::from_utf8_lossy(&bytes).into_owned();
            }
            bytes.push(b);
        }
        off += 8;
    }
    String::from_utf8_lossy(&bytes).into_owned()
}

fn write_mem(pid: i32, addr: u64, data: &[u8]) -> Result<(), String> {
    let mut i = 0;
    while i < data.len() {
        let mut word = [0u8; 8];
        let chunk = (data.len() - i).min(8);
        word[..chunk].copy_from_slice(&data[i..i + chunk]);
        let val = u64::from_ne_bytes(word);
        let ret = unsafe {
            ptrace(
                PTRACE_POKEDATA,
                pid,
                (addr + i as u64) as *mut c_void,
                val as *mut c_void,
            )
        };
        if ret != 0 {
            return Err(format!("PTRACE_POKEDATA failed: {}", std::io::Error::last_os_error()));
        }
        i += 8;
    }
    Ok(())
}

fn remote_call(pid: i32, orig: &UserPtRegs, func: u64, args: &[u64]) -> Result<u64, String> {
    let mut regs = *orig;
    for (idx, &arg) in args.iter().enumerate() {
        if idx < 8 {
            regs.regs[idx] = arg;
        }
    }
    regs.sp = (orig.sp - 64) & !15;
    regs.pc = func;
    regs.regs[30] = 0; // LR = 0 -> triggers SIGSEGV on return

    set_regs(pid, &regs)?;
    if unsafe { ptrace(PTRACE_CONT, pid, std::ptr::null_mut(), std::ptr::null_mut()) } != 0 {
        return Err(format!("PTRACE_CONT failed: {}", std::io::Error::last_os_error()));
    }

    let mut status: c_int = 0;
    loop {
        let w = unsafe { waitpid(pid, &mut status, WUNTRACED) };
        if w < 0 {
            return Err(format!("waitpid failed: {}", std::io::Error::last_os_error()));
        }
        if wifstopped(status) {
            let sig = wstopsig(status);
            if sig == 11 {
                // SIGSEGV at LR=0
                break;
            }
            // Forward other stop signals or continue
            unsafe {
                ptrace(
                    PTRACE_CONT,
                    pid,
                    std::ptr::null_mut(),
                    sig as usize as *mut c_void,
                );
            }
        }
    }

    let out = get_regs(pid)?;
    if out.pc != 0 {
        return Err(format!(
            "remote call crashed with SIGSEGV at pc=0x{:x}",
            out.pc
        ));
    }
    Ok(out.regs[0])
}

fn run() -> Result<(), String> {
    let so_path = env::args().nth(1).unwrap_or_else(default_so_path);
    let target_pat = env::args().nth(2);
    if !Path::new(&so_path).exists() {
        return Err(format!("hook library not found: {}", so_path));
    }
    let so_bytes = fs::read(&so_path).map_err(|e| format!("read {}: {}", so_path, e))?;

    let (pid, proc_name) = find_target_pid(target_pat.as_deref())
        .ok_or_else(|| "charger HAL service process not found".to_string())?;
    if is_already_injected(pid) {
        println!("{} (pid {}) already injected", proc_name, pid);
        return Ok(());
    }

    let remote_mmap = resolve_remote_sym(pid, "/libc.so", "libc.so", "mmap")?;
    let remote_munmap = resolve_remote_sym(pid, "/libc.so", "libc.so", "munmap")?;
    let remote_memfd = resolve_remote_sym(pid, "/libc.so", "libc.so", "memfd_create")?;
    let remote_close = resolve_remote_sym(pid, "/libc.so", "libc.so", "close")?;
    let remote_dlopen_ext =
        resolve_remote_sym(pid, "/libdl.so", "libdl.so", "android_dlopen_ext")?;
    let remote_dlerror = resolve_remote_sym(pid, "/libdl.so", "libdl.so", "dlerror")?;

    struct PtraceGuard {
        pid: i32,
    }
    impl Drop for PtraceGuard {
        fn drop(&mut self) {
            // SAFETY: pid was attached via PTRACE_ATTACH and must always be detached on unwind.
            unsafe { ptrace(PTRACE_DETACH, self.pid, std::ptr::null_mut(), std::ptr::null_mut()) };
        }
    }

    // SAFETY: PTRACE_ATTACH takes a valid target pid and null addr/data.
    if unsafe { ptrace(PTRACE_ATTACH, pid, std::ptr::null_mut(), std::ptr::null_mut()) } != 0 {
        return Err(format!("PTRACE_ATTACH failed: {}", std::io::Error::last_os_error()));
    }
    let _ptrace_guard = PtraceGuard { pid };

    let mut status: c_int = 0;
    // SAFETY: status is a valid stack c_int for waitpid.
    if unsafe { waitpid(pid, &mut status, WUNTRACED) } < 0 {
        return Err(format!("waitpid after attach failed: {}", std::io::Error::last_os_error()));
    }

    let orig_regs = get_regs(pid)?;
    let result = (|| -> Result<(), String> {
        let scratch = remote_call(
            pid,
            &orig_regs,
            remote_mmap,
            &[
                0,
                4096,
                PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS,
                u64::MAX,
                0,
            ],
        )?;
        if scratch == u64::MAX || scratch == 0 {
            return Err("remote mmap failed".to_string());
        }

        let name = b"chg_hook\0";
        write_mem(pid, scratch, name)?;

        let memfd = remote_call(pid, &orig_regs, remote_memfd, &[scratch, 0])? as i64;
        if memfd < 0 {
            let _ = remote_call(pid, &orig_regs, remote_munmap, &[scratch, 4096]);
            return Err(format!("remote memfd_create failed: {}", memfd));
        }

        let proc_fd_path = format!("/proc/{}/fd/{}", pid, memfd);
        {
            let mut f = File::create(&proc_fd_path)
                .map_err(|e| format!("open {}: {}", proc_fd_path, e))?;
            f.write_all(&so_bytes)
                .map_err(|e| format!("write memfd: {}", e))?;
        }

        let ext = AndroidDlextInfo {
            flags: ANDROID_DLEXT_USE_LIBRARY_FD,
            reserved_addr: 0,
            reserved_size: 0,
            relro_fd: 0,
            library_fd: memfd as i32,
            library_fd_offset: 0,
            library_namespace: 0,
        };
        // SAFETY: ext is a #[repr(C)] POD struct with no padding invariants violated for byte reading.
        let ext_bytes = unsafe {
            std::slice::from_raw_parts(
                &ext as *const _ as *const u8,
                std::mem::size_of::<AndroidDlextInfo>(),
            )
        };
        let ext_addr = scratch + 64;
        write_mem(pid, ext_addr, ext_bytes)?;

        let handle = remote_call(
            pid,
            &orig_regs,
            remote_dlopen_ext,
            &[scratch, RTLD_NOW, ext_addr],
        )?;
        let dlerr_msg = if handle == 0 {
            let err_ptr = remote_call(pid, &orig_regs, remote_dlerror, &[])?;
            if err_ptr != 0 {
                read_remote_cstr(pid, err_ptr)
            } else {
                "unknown dlerror".to_string()
            }
        } else {
            String::new()
        };
        let _ = remote_call(pid, &orig_regs, remote_close, &[memfd as u64]);
        let _ = remote_call(pid, &orig_regs, remote_munmap, &[scratch, 4096]);

        if handle == 0 {
            return Err(format!("remote android_dlopen_ext failed: {}", dlerr_msg));
        }
        println!(
            "Injected {} into {} (pid {}), handle=0x{:x}",
            so_path, proc_name, pid, handle
        );
        Ok(())
    })();

    let _ = set_regs(pid, &orig_regs);
    drop(_ptrace_guard);
    result
}

fn main() {
    if let Err(e) = run() {
        eprintln!("chg_inject error: {}", e);
        std::process::exit(1);
    }
}

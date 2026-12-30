// BepInEx6-iOS — native MonoVM host
//
// Boot chain (source-level iOS native port of BepInEx 6, no compatibility layer):
//   injected libBepInEx6IOS.dylib
//     -> constructor: async dispatch to main queue (never init Mono inside dyld)
//     -> wait for debug JIT (CS_DEBUGGED / P_TRACED)
//     -> MonoVM embedded in this dylib (MAP_JIT + pure JIT, .NET 8 BCL)
//     -> Dobby iOS execute-only flip linked in (vm_read + anonymous page + vm_write), no brk
//     -> set standard Doorstop environment variables
//     -> load BepInEx/core/BepInEx.Unity.IL2CPP.dll
//     -> invoke BepInEx.Unity.IL2CPP.IOSDoorstop.Start()
//     -> upstream BepInEx 6 chain runs on iOS with PC mods unchanged
//
// Build: ios-host/build-ios.sh (iPhoneOS arm64)

#define _GNU_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/proc.h>
#include <mach/mach.h>
#include <mach/vm_region.h>
#include <mach/vm_map.h>
#include <mach/vm_statistics.h>
#include <mach-o/dyld.h>
#include <dispatch/dispatch.h>
#include <os/log.h>
#include <signal.h>
#include <ucontext.h>
#include <setjmp.h>
#include <libkern/OSCacheControl.h>

// iOS SDK strips <sys/codesign.h>; csops is exported by libSystem.
extern int csops(int pid, unsigned int ops, void *useraddr, unsigned long usersize);
extern char *NSHomeDirectory(void);
#ifndef CS_OPS_STATUS
#define CS_OPS_STATUS 0
#endif
extern kern_return_t mach_vm_region_recurse(vm_map_t target_task,
                                            mach_vm_address_t *address,
                                            mach_vm_size_t *size,
                                            natural_t *nesting_depth,
                                            vm_region_recurse_info_t info,
                                            mach_msg_type_number_t *infoCnt);
#ifndef VM_REGION_SUBMAP_INFO_COUNT_64
#define VM_REGION_SUBMAP_INFO_COUNT_64 \
    ((mach_msg_type_number_t)(sizeof(struct vm_region_submap_info_64) / sizeof(natural_t)))
#endif

#ifndef CS_DEBUGGED
#define CS_DEBUGGED 0x10000000
#endif
#ifndef CS_HARD
#define CS_HARD 0x00000100
#endif
#ifndef CS_KILL
#define CS_KILL 0x00000200
#endif

#include <mono/jit/jit.h>
#include <mono/metadata/assembly.h>
#include <mono/metadata/appdomain.h>
#include <mono/metadata/class.h>
#include <mono/metadata/image.h>
#include <mono/metadata/object.h>
#include <mono/metadata/threads.h>
#include <mono/metadata/mono-config.h>

extern void mono_jit_set_aot_only(int aot_only);
extern void mono_setmmapjit(int flag);

#ifndef P_TRACED
#define P_TRACED 0x00000800
#endif

static os_log_t g_log;
static char g_logpath[1024];

static void hlog(const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    printf("[BepInEx6-iOS] %s\n", buf);
    fflush(stdout);
    if (g_log) os_log(g_log, "%{public}s", buf);

    if (g_logpath[0]) {
        FILE *f = fopen(g_logpath, "a");
        if (f) {
            fprintf(f, "%s\n", buf);
            fclose(f);
        }
    }
}

static void mkdirs(const char *path) {
    char tmp[1024];
    size_t len = strlen(path);
    if (len >= sizeof(tmp)) return;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static int file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

// Detect the debugger-attached JIT entitlement granted by StikDebug / debugserver.
static int debug_jit_ready(void) {
    int csflags = 0;
    if (csops(getpid(), CS_OPS_STATUS, &csflags, sizeof(csflags)) == 0 && (csflags & CS_DEBUGGED))
        return 1;
    struct kinfo_proc info;
    memset(&info, 0, sizeof(info));
    size_t len = sizeof(info);
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid() };
    if (sysctl(mib, 4, &info, &len, NULL, 0) == 0 && len > 0)
        return (info.kp_proc.p_flag & P_TRACED) ? 1 : 0;
    return 0;
}

static int wait_for_debug_jit(void) {
    const char *env = getenv("BEPINEX6_JIT_WAIT_MS");
    long timeout_ms = env ? strtol(env, NULL, 10) : 2000;
    if (timeout_ms < 0) timeout_ms = 0;
    for (long waited = 0; waited <= timeout_ms; waited += 100) {
        if (debug_jit_ready()) {
            hlog("debug JIT ready (CS_DEBUGGED/P_TRACED) after %ldms", waited);
            return 1;
        }
        usleep(100000);
    }
    hlog("WARNING: no debugger JIT detected after %ldms; MonoVM will still attempt MAP_JIT", timeout_ms);
    return 0;
}

// Route constants shared with code_page.c.
#define BEPINEX6_JIT_ROUTE_E 1 /* MAP_JIT(RW) -> write -> mprotect(R-X) -> execute */
#define BEPINEX6_JIT_ROUTE_A 2 /* MAP_JIT(R-X) -> vm_write -> execute */

static sigjmp_buf g_jit_fault_jmp;
static void jit_fault_handler(int sig) {
    siglongjmp(g_jit_fault_jmp, 1);
}

static int page_prot_status(void *p, vm_prot_t *cur, vm_prot_t *maxprot) {
    struct vm_region_submap_info_64 info;
    mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
    mach_vm_address_t a = (mach_vm_address_t)(uintptr_t)p;
    mach_vm_size_t sz = 0;
    natural_t depth = 0;
    kern_return_t kr = mach_vm_region_recurse(mach_task_self(), &a, &sz, &depth,
                                             (vm_region_recurse_info_t)&info, &cnt);
    if (kr != KERN_SUCCESS) return -1;
    *cur = info.protection;
    *maxprot = info.max_protection;
    return 0;
}

// Probe which MAP_JIT write/execute route the kernel actually permits on this
// device/iOS version (verified approach from AUI-Mod-Loader on-device tests).
// pthread_jit_write_protect_np is not exported on iOS; plain RWX SIGBUSes.
static int probe_jit_write_route(void) {
    const unsigned int ret_insn = 0xD65F03C0u; // arm64 ret
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 16384;

    struct sigaction sa, old_sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = jit_fault_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGBUS, &sa, &old_sa);

    int route = 0;

    // Route E: MAP_JIT(RW) -> write -> mprotect(R-X) -> execute.
    void *p = mmap(NULL, (size_t)ps, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p != MAP_FAILED) {
        vm_prot_t cur = 0, mx = 0;
        if (page_prot_status(p, &cur, &mx) == 0 && (cur & VM_PROT_WRITE)) {
            *(unsigned int *)p = ret_insn;
            if (mprotect(p, (size_t)ps, PROT_READ | PROT_EXEC) == 0 &&
                page_prot_status(p, &cur, &mx) == 0 && !(cur & VM_PROT_WRITE)) {
                sys_icache_invalidate(p, (size_t)ps);
                if (sigsetjmp(g_jit_fault_jmp, 1) == 0) {
                    ((void (*)(void))p)();
                    route = BEPINEX6_JIT_ROUTE_E;
                    hlog("JIT route E OK: MAP_JIT(RW) -> mprotect(R-X)");
                } else {
                    hlog("JIT route E execution faulted");
                }
            }
        }
        munmap(p, (size_t)ps);
    } else {
        hlog("JIT route E MAP_JIT(RW) rejected errno=%d", errno);
    }

    // Route A: MAP_JIT(R-X) + vm_write (debugserver-style self write).
    if (!route) {
        p = mmap(NULL, (size_t)ps, PROT_READ | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p != MAP_FAILED) {
            kern_return_t kr = vm_write(mach_task_self(), (vm_address_t)(uintptr_t)p,
                                        (vm_offset_t)(uintptr_t)&ret_insn, sizeof(ret_insn));
            if (kr == KERN_SUCCESS) {
                sys_icache_invalidate(p, (size_t)ps);
                if (sigsetjmp(g_jit_fault_jmp, 1) == 0) {
                    ((void (*)(void))p)();
                    route = BEPINEX6_JIT_ROUTE_A;
                    hlog("JIT route A OK: MAP_JIT(R-X) + vm_write");
                } else {
                    hlog("JIT route A execution faulted");
                }
            }
            munmap(p, (size_t)ps);
        }
    }

    sigaction(SIGBUS, &old_sa, NULL);
    if (!route) hlog("WARNING: no MAP_JIT write/execute route succeeded");
    return route;
}

static int g_jit_route = 0;
int BepInEx6IOS_JitWriteRoute(void) {
    return g_jit_route;
}

/* ---------------------------------------------------------------------------
 * Chained crash diagnostics + JIT page SIGBUS self-heal (AUI R158/R220/R247).
 * Mono installs its own SIGSEGV/SIGBUS handlers in mono_jit_init; we chain
 * on top of them rather than replacing them. A fault on an anonymous JIT page
 * currently flipped RW (no X, max has X+W) is restored to R-X in place so the
 * CPU can retry the fetch; everything else is logged with page protections and
 * forwarded to Mono's original handler.
 * ------------------------------------------------------------------------ */
static struct sigaction g_old_segv, g_old_bus, g_old_abrt, g_old_ill;
static int g_chained = 0;
static int g_self_heals = 0;
static uintptr_t g_last_heal_page = 0;
static int g_last_heal_repeat = 0;

static void log_crash(int sig, siginfo_t *si, void *ucv) {
    uintptr_t pc = 0, sp = 0;
#ifdef __arm64__
    if (ucv) {
        ucontext_t *uc = (ucontext_t *)ucv;
        pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
        sp = (uintptr_t)uc->uc_mcontext->__ss.__sp;
    }
#endif
    uintptr_t fa = si ? (uintptr_t)si->si_addr : 0;
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 16384;
    vm_address_t a = (vm_address_t)(fa & ~(uintptr_t)(ps - 1));
    vm_size_t sz = 0;
    vm_region_basic_info_data_64_t bi;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj = MACH_PORT_NULL;
    kern_return_t kr = vm_region_64(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64,
                                    (vm_region_info_t)&bi, &cnt, &obj);
    if (kr == KERN_SUCCESS)
        hlog("CRASH sig=%d code=%d fault=0x%lx pc=0x%lx sp=0x%lx prot=%d max=%d shared=%d region=0x%lx+0x%lx",
             sig, si ? si->si_code : 0, fa, pc, sp, bi.protection, bi.max_protection,
             bi.shared, (uintptr_t)a, (uint64_t)sz);
    else
        hlog("CRASH sig=%d code=%d fault=0x%lx pc=0x%lx sp=0x%lx (vm_region_64 kr=%d)",
             sig, si ? si->si_code : 0, fa, pc, sp, (int)kr);
}

static int try_self_heal_jit_page(int sig, siginfo_t *si) {
    if ((sig != SIGBUS && sig != SIGSEGV) || !si || !si->si_addr) return 0;
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 16384;
    uintptr_t pg = (uintptr_t)si->si_addr & ~(uintptr_t)(ps - 1);
    vm_address_t a = (vm_address_t)pg;
    vm_size_t sz = 0;
    vm_region_basic_info_data_64_t bi;
    mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t obj = MACH_PORT_NULL;
    kern_return_t kr = vm_region_64(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64,
                                    (vm_region_info_t)&bi, &cnt, &obj);
    if (kr != KERN_SUCCESS || pg < (uintptr_t)a || pg >= (uintptr_t)a + (uintptr_t)sz)
        return 0;
    /* Private anonymous JIT region only; never touch signed __TEXT (shared=2, max has no W). */
    if (bi.shared > 1) return 0;
    if (!(bi.max_protection & VM_PROT_EXECUTE) || !(bi.max_protection & VM_PROT_WRITE)) return 0;
    if (!(bi.protection & VM_PROT_WRITE) || (bi.protection & VM_PROT_EXECUTE)) return 0;

    if (g_last_heal_page == pg) {
        if (++g_last_heal_repeat > 256) return 0;
    } else {
        g_last_heal_page = pg;
        g_last_heal_repeat = 1;
    }
    vm_prot_t want = (vm_prot_t)((bi.max_protection & ~VM_PROT_WRITE) | VM_PROT_READ | VM_PROT_EXECUTE);
    kern_return_t pkr = vm_protect(mach_task_self(), (vm_address_t)pg, (vm_size_t)ps, FALSE, want);
    if (pkr != KERN_SUCCESS) return 0;
    sys_icache_invalidate((void *)pg, (size_t)ps);
    g_self_heals++;
    if (g_self_heals <= 32 || g_self_heals % 100 == 0)
        hlog("JIT page self-heal #%d: 0x%lx -> R-X", g_self_heals, pg);
    return 1;
}

static void chained_handler(int sig, siginfo_t *si, void *ucv) {
    if (try_self_heal_jit_page(sig, si)) return;
    log_crash(sig, si, ucv);
    struct sigaction *old = NULL;
    switch (sig) {
        case SIGSEGV: old = &g_old_segv; break;
        case SIGBUS:  old = &g_old_bus;  break;
        case SIGABRT: old = &g_old_abrt; break;
        case SIGILL:  old = &g_old_ill;  break;
        default: break;
    }
    if (old && (old->sa_flags & SA_SIGINFO) && old->sa_sigaction) {
        old->sa_sigaction(sig, si, ucv);
        return;
    }
    if (old && old->sa_handler == SIG_IGN) return;
    if (old && old->sa_handler && old->sa_handler != SIG_DFL) {
        old->sa_handler(sig);
        return;
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void install_chained_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = chained_handler;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &g_old_segv);
    sigaction(SIGBUS,  &sa, &g_old_bus);
    sigaction(SIGABRT, &sa, &g_old_abrt);
    sigaction(SIGILL,  &sa, &g_old_ill);
    g_chained = 1;
    hlog("chained crash handlers installed (JIT page SIGBUS self-heal active)");
}

// Locate UnityFramework.framework/UnityFramework in the host app bundle.
static int find_unity_framework(char *out, size_t cap) {
    const char *override = getenv("BEPINEX6_IOS_UNITY_FRAMEWORK");
    if (override && file_exists(override)) {
        snprintf(out, cap, "%s", override);
        return 1;
    }

    char exe[1024];
    uint32_t exe_len = sizeof(exe);
    if (_NSGetExecutablePath(exe, &exe_len) != 0) return 0;
    char *slash = strrchr(exe, '/');
    if (!slash) return 0;
    *slash = '\0';

    snprintf(out, cap, "%s/Frameworks/UnityFramework.framework/UnityFramework", exe);
    if (file_exists(out)) return 1;
    snprintf(out, cap, "%s/UnityFramework.framework/UnityFramework", exe);
    if (file_exists(out)) return 1;
    return 0;
}

static void self_path(char *out, size_t cap) {
    Dl_info info;
    if (dladdr((void *)&hlog, &info) && info.dli_fname) {
        snprintf(out, cap, "%s", info.dli_fname);
    } else {
        uint32_t len = (uint32_t)cap;
        _NSGetExecutablePath(out, &len);
    }
}

// Copy core assemblies from the read-only app bundle into the writable Documents root.
// Only missing files are copied; existing files are never overwritten (user config/plugins).
static void sync_core(const char *src, const char *dst) {
    DIR *d = opendir(src);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        size_t len = strlen(name);
        if (len < 5 || strcmp(name + len - 4, ".dll") != 0) continue;
        char from[1024], to[1024];
        snprintf(from, sizeof(from), "%s/%s", src, name);
        snprintf(to, sizeof(to), "%s/%s", dst, name);
        if (file_exists(to)) continue;
        int in = open(from, O_RDONLY);
        if (in < 0) continue;
        int out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out < 0) { close(in); continue; }
        char buf[16384];
        ssize_t n;
        while ((n = read(in, buf, sizeof(buf))) > 0) {
            ssize_t off = 0;
            while (off < n) {
                ssize_t w = write(out, buf + off, (size_t)(n - off));
                if (w <= 0) break;
                off += w;
            }
        }
        close(in);
        close(out);
    }
    closedir(d);
}

static void setup_dllmaps(const char *self, const char *unity_framework) {
    // .NET 8 CoreLib P/Invoke shims statically linked into this dylib.
    static const char *shims[] = {
        "libSystem.Native.dylib",
        "libSystem.Globalization.Native.dylib",
        "libSystem.IO.Compression.Native.dylib",
        "libSystem.Net.Security.Native.dylib",
        "libSystem.Security.Cryptography.Native.Apple.dylib",
        NULL
    };
    for (int i = 0; shims[i]; i++) {
        char name[256];
        size_t L = strlen(shims[i]);
        memcpy(name, shims[i], L - 6);
        name[L - 6] = '\0';
        mono_dllmap_insert(NULL, name, NULL, self, NULL);
    }
    hlog("dllmap: 4 libSystem.* shims -> self");

    // Net.Security.Native needs GSS (absent on iOS); use the official iOS dylib.
    char self_dir[1024], sec_path[1024];
    snprintf(self_dir, sizeof(self_dir), "%s", self);
    char *slash = strrchr(self_dir, '/');
    if (slash) *slash = '\0';
    snprintf(sec_path, sizeof(sec_path), "%s/native/libSystem.Net.Security.Native.dylib", self_dir);
    if (file_exists(sec_path))
        mono_dllmap_insert(NULL, "libSystem.Net.Security.Native", NULL, sec_path, NULL);
    hlog("dllmap: libSystem.Net.Security.Native -> %s", file_exists(sec_path) ? sec_path : "(unavailable)");

    // [DllImport("dobby")] and [DllImport("BepInEx6IOS")] resolve to the
    // statically linked iOS arm64 Dobby + code-page primitives in this dylib.
    mono_dllmap_insert(NULL, "dobby", NULL, self, NULL);
    mono_dllmap_insert(NULL, "BepInEx6IOS", NULL, self, NULL);
    hlog("dllmap: dobby + BepInEx6IOS -> self");

    if (unity_framework[0]) {
        static const char *aliases[] = {
            "GameAssembly", "GameAssembly.dll", "GameAssembly.dylib",
            "UserAssembly", "UserAssembly.dll", NULL
        };
        for (int i = 0; aliases[i]; i++)
            mono_dllmap_insert(NULL, aliases[i], NULL, unity_framework, NULL);
        hlog("dllmap: GameAssembly* -> %s", unity_framework);
    }
}

static void boot(void) {
    g_log = os_log_create("dev.bepinex6.ios", "host");
    char homepage[1024];
    const char *home = NSHomeDirectory();
    if (!home || !*home) home = getenv("HOME");
    if (!home || !*home) home = "/var/mobile";

    // Writable BepInEx root under Documents; Paths.cs / IOSDoorstop.cs map the
    // same layout in managed source (no Doorstop env-var indirection).
    snprintf(homepage, sizeof(homepage), "%s/Documents/BepInEx", home);
    char root[1024], core[1024], cfgdir[1024], plugins[1024], patchers[1024];
    char interop[1024], cache[1024], invoke[1024];
    char self[1024], fw[1024], bundle_core[1024];

    snprintf(core,     sizeof(core),     "%s/core", homepage);
    snprintf(cfgdir,   sizeof(cfgdir),   "%s/config", homepage);
    snprintf(plugins,  sizeof(plugins),  "%s/plugins", homepage);
    snprintf(patchers, sizeof(patchers), "%s/patchers", homepage);
    snprintf(interop,  sizeof(interop),  "%s/interop", homepage);
    snprintf(cache,    sizeof(cache),    "%s/cache", homepage);
    snprintf(invoke,   sizeof(invoke),   "%s/BepInEx.Unity.IL2CPP.dll", core);
    snprintf(g_logpath, sizeof(g_logpath), "%s/BepInEx6-iOS-host.log", homepage);

    mkdirs(core); mkdirs(cfgdir); mkdirs(plugins);
    mkdirs(patchers); mkdirs(interop); mkdirs(cache);

    hlog("BepInEx6-iOS host starting, pid=%d", getpid());
    self_path(self, sizeof(self));
    find_unity_framework(fw, sizeof(fw));
    hlog("self=%s", self);
    hlog("unity_framework=%s", fw[0] ? fw : "(not found)");
    hlog("writable root=%s", homepage);

    // Core assemblies live in <app>/BepInEx/core; sync them to the writable root once.
    {
        char exe[1024];
        uint32_t l = sizeof(exe);
        if (_NSGetExecutablePath(exe, &l) == 0) {
            char *s = strrchr(exe, '/');
            if (s) { *s = '\0'; snprintf(bundle_core, sizeof(bundle_core), "%s/BepInEx/core", exe); }
        }
    }
    if (file_exists(bundle_core)) sync_core(bundle_core, core);
    if (!file_exists(invoke)) {
        hlog("FATAL: %s missing (deploy BepInEx/core with the IPA)", invoke);
        return;
    }

    // BepInEx.cfg defaults are defined in managed source (Il2CppInteropManager /
    // Paths / Il2CppInteropRuntime); no host-generated config overrides.

    // Mono assembly resolver search path (Mono runtime requirement, not Doorstop vars).
    char search[2048];
    snprintf(search, sizeof(search), "%s:%s:%s:%s", core, plugins, patchers, interop);
    setenv("MONO_PATH", search, 1);

    hlog("invoke=%s", invoke);
    hlog("MONO_PATH=%s", search);

    wait_for_debug_jit();
    g_jit_route = probe_jit_write_route();

    // Mono runtime parameters required on iOS (set before mono_jit_init):
    //   explicit-null-checks: iOS JIT cannot rely on hardware NULL trap pages
    //   major=marksweep:      serial GC, no concurrent RO page write barriers
    if (!getenv("MONO_DEBUG")) setenv("MONO_DEBUG", "explicit-null-checks", 1);
    if (!getenv("MONO_GC_PARAMS")) setenv("MONO_GC_PARAMS", "major=marksweep", 1);
    hlog("MONO_DEBUG=%s MONO_GC_PARAMS=%s", getenv("MONO_DEBUG"), getenv("MONO_GC_PARAMS"));

    // iOS enforces W^X: JIT code must be MAP_JIT, and pure-IL BCL must be JIT'd from IL.
    // Our MonoVM is built from dotnet/runtime v8.0.32 with the iOS W^X write-window
    // flip, sdb-trampoline bypass and dllmap enabled (ios-host/mono/build_mono_ios.sh).
    mono_setmmapjit(1);
    mono_jit_set_aot_only(0);
    setup_dllmaps(self, fw);
    mono_config_parse(NULL);

    MonoDomain *domain = mono_jit_init_version("BepInEx6-iOS", "v4.0.30319");
    if (!domain) { hlog("FATAL: mono_jit_init_version failed"); return; }
    hlog("MonoVM initialized");
    install_chained_handlers();

    mono_thread_attach(domain);

    MonoAssembly *bepin_asm = mono_domain_assembly_open(domain, invoke);
    if (!bepin_asm) { hlog("FATAL: cannot open %s", invoke); return; }
    MonoImage *img = mono_assembly_get_image(bepin_asm);
    MonoClass *klass = mono_class_from_name(img, "BepInEx.Unity.IL2CPP", "IOSDoorstop");
    if (!klass) { hlog("FATAL: IOSDoorstop not found"); return; }
    MonoMethod *start = mono_class_get_method_from_name(klass, "Start", 0);
    if (!start) { hlog("FATAL: IOSDoorstop.Start() not found"); return; }

    MonoObject *exc = NULL;
    mono_runtime_invoke(start, NULL, NULL, &exc);
    if (exc) {
        MonoString *str = mono_object_to_string(exc, NULL);
        hlog("IOSDoorstop.Start() threw: %s",
             str ? mono_string_to_utf8((MonoString *)str) : "(unknown exception)");
    } else {
        hlog("IOSDoorstop.Start() returned (BepInEx 6 chain active)");
    }
    // Keep the Mono domain alive for plugins.
}

__attribute__((constructor))
static void on_load(void) {
    signal(SIGSEGV, SIG_DFL);
    // Never initialize Mono inside dyld's constructor stack (loader lock deadlock).
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.3 * NSEC_PER_SEC)),
                   dispatch_get_main_queue(), ^{ boot(); });
}

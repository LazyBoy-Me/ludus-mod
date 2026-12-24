#include <jni.h>
#include <android/log.h>
#include <dlfcn.h>
#include <link.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/mman.h>
#include <cstdarg>
#include <cstring>
#include <cstdio>
#include <cstdint>
#include <string>
#include <mutex>
#include <signal.h>
#include <ucontext.h>

#define TAG "LudusMod"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

namespace {

// ---------------------------------------------------------------- il2cpp api
struct Il2CppDomain;
struct Il2CppAssembly;
struct Il2CppImage;
struct Il2CppClass;
struct Il2CppMethodInfo;
struct Il2CppObject;
struct Il2CppType;

typedef const Il2CppAssembly* const* (*fn_domain_get_assemblies)(const Il2CppDomain*, size_t*);
typedef Il2CppDomain* (*fn_domain_get)();
typedef const Il2CppImage* (*fn_assembly_get_image)(const Il2CppAssembly*);
typedef Il2CppClass* (*fn_class_from_name)(const Il2CppImage*, const char*, const char*);
typedef const char* (*fn_class_get_name)(Il2CppClass*);
typedef Il2CppClass* (*fn_class_get_parent)(Il2CppClass*);
typedef void* (*fn_class_get_methods)(Il2CppClass*, void**);
typedef const char* (*fn_method_get_name)(const Il2CppMethodInfo*);
typedef uint32_t (*fn_method_get_param_count)(const Il2CppMethodInfo*);
typedef const Il2CppType* (*fn_method_get_param)(const Il2CppMethodInfo*, uint32_t);
typedef Il2CppClass* (*fn_class_from_il2cpp_type)(const Il2CppType*);
typedef const char* (*fn_class_get_namespace)(Il2CppClass*);
typedef bool (*fn_method_is_generic)(const Il2CppMethodInfo*);
typedef Il2CppMethodInfo* (*fn_class_get_method_from_name)(Il2CppClass*, const char*, int);
typedef Il2CppObject* (*fn_runtime_invoke)(const Il2CppMethodInfo*, void*, void**, Il2CppObject**);
typedef Il2CppObject* (*fn_object_new)(Il2CppClass*);
typedef void* (*fn_object_unbox)(Il2CppObject*);
typedef Il2CppClass* (*fn_object_get_class)(Il2CppObject*);
typedef const Il2CppType* (*fn_class_get_type)(Il2CppClass*);
typedef Il2CppObject* (*fn_type_get_object)(const Il2CppType*);
typedef void (*fn_format_exception)(const Il2CppObject*, char*, int);
typedef void* (*fn_thread_attach)(Il2CppDomain*);
typedef Il2CppObject* (*fn_string_new)(const char*);

struct Api {
    void* handle = nullptr;
    fn_domain_get domain_get = nullptr;
    fn_domain_get_assemblies domain_get_assemblies = nullptr;
    fn_assembly_get_image assembly_get_image = nullptr;
    fn_class_from_name class_from_name = nullptr;
    fn_class_get_name class_get_name = nullptr;
    fn_class_get_parent class_get_parent = nullptr;
    fn_class_get_methods class_get_methods = nullptr;
    fn_method_get_name method_get_name = nullptr;
    fn_method_get_param_count method_get_param_count = nullptr;
    fn_method_get_param method_get_param = nullptr;
    fn_class_from_il2cpp_type class_from_il2cpp_type = nullptr;
    fn_class_get_namespace class_get_namespace = nullptr;
    fn_method_is_generic method_is_generic = nullptr;
    fn_class_get_method_from_name class_get_method_from_name = nullptr;
    fn_runtime_invoke runtime_invoke = nullptr;
    fn_object_new object_new = nullptr;
    fn_object_unbox object_unbox = nullptr;
    fn_object_get_class object_get_class = nullptr;
    fn_class_get_type class_get_type = nullptr;
    fn_type_get_object type_get_object = nullptr;
    fn_format_exception format_exception = nullptr;
    fn_thread_attach thread_attach = nullptr;
    fn_string_new string_new = nullptr;
    bool ok = false;
};

Api api;
volatile int g_state = 0; // 0 starting, 1 api ready, 2 game resolved, -1 fault
std::mutex g_lock;
std::string g_log_path;
int g_log_fd = -1;
bool g_booted = false;
thread_local bool g_attached = false;
thread_local bool g_on_unity_thread = false;
uintptr_t g_mod_base = 0;
uintptr_t g_il2cpp_base = 0;

// crash diagnostics: write fatal signals straight into the menu log fd
struct sigaction g_prev_segv, g_prev_abrt, g_prev_bus, g_prev_ill, g_prev_fpe;
bool g_sig_installed = false;

void write_all(int fd, const char* s, size_t n) {
    while (n > 0) {
        ssize_t w = write(fd, s, n);
        if (w <= 0) break;
        s += w;
        n -= (size_t)w;
    }
}

volatile sig_atomic_t g_in_signal = 0;

void fatal_signal_handler(int sig, siginfo_t* info, void* uctx) {
    if (g_in_signal) _exit(128 + sig);
    g_in_signal = 1;
    int fd = g_log_fd;
    if (fd >= 0) {
        uintptr_t pc = 0, lr = 0, sp = 0, fp = 0;
        uintptr_t addr = (uintptr_t)(info ? info->si_addr : nullptr);
#if defined(__aarch64__)
        if (uctx) {
            ucontext_t* uc = (ucontext_t*)uctx;
            pc = (uintptr_t)uc->uc_mcontext.pc;
            fp = (uintptr_t)uc->uc_mcontext.regs[29];
            lr = (uintptr_t)uc->uc_mcontext.regs[30];
            sp = (uintptr_t)uc->uc_mcontext.sp;
        }
#elif defined(__arm__)
        if (uctx) {
            ucontext_t* uc = (ucontext_t*)uctx;
            pc = (uintptr_t)uc->uc_mcontext.arm_pc;
            lr = (uintptr_t)uc->uc_mcontext.arm_lr;
            sp = (uintptr_t)uc->uc_mcontext.arm_sp;
            fp = (uintptr_t)uc->uc_mcontext.arm_fp;
        }
#endif
        auto off = [](uintptr_t addr, uintptr_t base) -> long {
            if (base && addr >= base && (addr - base) < 0x30000000UL)
                return (long)(addr - base);
            return -1L;
        };
        char buf[384];
        int n = snprintf(buf, sizeof(buf),
                "\n==== [native] FATAL SIGNAL %d code=%d addr=%p pc=%p lr=%p sp=%p fp=%p pc_mod=0x%lx pc_il2cpp=0x%lx lr_mod=0x%lx lr_il2cpp=0x%lx\n",
                sig, info ? info->si_code : 0, (void*)addr, (void*)pc,
                (void*)lr, (void*)sp, (void*)fp,
                off(pc, g_mod_base), off(pc, g_il2cpp_base),
                off(lr, g_mod_base), off(lr, g_il2cpp_base));
        if (n > 0) {
            if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
            write_all(fd, buf, (size_t)n);
        }
    }
    struct sigaction* prev = nullptr;
    switch (sig) {
        case SIGSEGV: prev = &g_prev_segv; break;
        case SIGABRT: prev = &g_prev_abrt; break;
        case SIGBUS:  prev = &g_prev_bus;  break;
        case SIGILL:  prev = &g_prev_ill;  break;
        case SIGFPE:  prev = &g_prev_fpe;  break;
    }
    // Give crash reporters (Crashlytics) a chance to run, then make sure the
    // process really dies instead of re-executing the faulting instruction.
    if (prev && (prev->sa_flags & SA_SIGINFO) && prev->sa_sigaction &&
        prev->sa_sigaction != fatal_signal_handler) {
        prev->sa_sigaction(sig, info, uctx);
    } else if (prev && prev->sa_handler && prev->sa_handler != SIG_DFL &&
               prev->sa_handler != SIG_IGN && prev->sa_handler != (void(*)(int))fatal_signal_handler) {
        prev->sa_handler(sig);
    }
    signal(sig, SIG_DFL);
    raise(sig);
    _exit(128 + sig);
}

void install_one_signal(int sig, struct sigaction* prev) {
    struct sigaction cur;
    memset(&cur, 0, sizeof(cur));
    if (sigaction(sig, nullptr, &cur) == 0) {
        if ((cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == fatal_signal_handler) {
            return; // already installed and chaining to the latest previous handler
        }
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = fatal_signal_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, prev);
}

void install_signal_handlers() {
    // Re-install before risky native calls: Crashlytics/other libraries may
    // replace handlers after our early ContentProvider-time install.
    g_sig_installed = true;
    install_one_signal(SIGSEGV, &g_prev_segv);
    install_one_signal(SIGABRT, &g_prev_abrt);
    install_one_signal(SIGBUS, &g_prev_bus);
    install_one_signal(SIGILL, &g_prev_ill);
    install_one_signal(SIGFPE, &g_prev_fpe);
}

// caches (always refreshed, never trusted across a scene/state reload)
void* g_controller = nullptr; // SharedController*
void* g_player = nullptr;     // Player*
void* g_resources = nullptr;  // DictionarySignalProp<ResourceType,int,int>*
uint64_t g_last_resolve_ms = 0;

// Resource freeze floors: after an add succeeds, keep the resource at or
// above that value if a server state sync / scene reload overwrites it.
int g_floor[32] = {0};
uint64_t g_last_restore_ms[32] = {0};

uint64_t mono_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

// cheats applied
bool g_no_ads = false;
bool g_free_upgrades = false;
bool g_pass_unlocked = false;
bool g_unlimited_match_coins = false;
bool g_free_spend = false;
bool g_reload_protection = false;
bool g_local_action_bypass = false;
bool g_bypass_wait_logged = false;

void nlog(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    LOGI("%s", buf);
    if (g_log_fd < 0 && !g_log_path.empty()) {
        g_log_fd = open(g_log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    }
    if (g_log_fd >= 0) {
        char line[1200];
        int len = snprintf(line, sizeof(line), "[native] %s\n", buf);
        if (len > 0) { ssize_t r = write(g_log_fd, line, (size_t)len); (void)r; }
    }
}

template <typename T>
bool load_sym(void* h, const char* name, T* out, bool required = true) {
    dlerror();
    void* p = dlsym(h, name);
    if (!p) {
        if (required) nlog("missing symbol %s", name);
        return false;
    }
    *out = reinterpret_cast<T>(p);
    return true;
}

bool load_api() {
    if (api.ok) return true;
    nlog("load_api: opening libil2cpp.so");
    void* h = dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD);
    if (!h) h = dlopen("libil2cpp.so", RTLD_NOW);
    nlog("load_api: handle=%p", h);
    if (!h) return false;
    api.handle = h;
    {
        Dl_info di;
        std::memset(&di, 0, sizeof(di));
        if (dladdr((void*)&load_api, &di) && di.dli_fbase) g_mod_base = (uintptr_t)di.dli_fbase;
        std::memset(&di, 0, sizeof(di));
        void* dg = dlsym(h, "il2cpp_domain_get");
        if (dg && dladdr(dg, &di) && di.dli_fbase) g_il2cpp_base = (uintptr_t)di.dli_fbase;
        nlog("load_api: bases mod=%p il2cpp=%p", (void*)g_mod_base, (void*)g_il2cpp_base);
    }
    bool all = true;
    all &= load_sym(h, "il2cpp_domain_get", &api.domain_get);
    all &= load_sym(h, "il2cpp_domain_get_assemblies", &api.domain_get_assemblies);
    all &= load_sym(h, "il2cpp_assembly_get_image", &api.assembly_get_image);
    all &= load_sym(h, "il2cpp_class_from_name", &api.class_from_name);
    all &= load_sym(h, "il2cpp_class_get_name", &api.class_get_name);
    all &= load_sym(h, "il2cpp_class_get_parent", &api.class_get_parent);
    all &= load_sym(h, "il2cpp_class_get_methods", &api.class_get_methods);
    all &= load_sym(h, "il2cpp_method_get_name", &api.method_get_name);
    all &= load_sym(h, "il2cpp_method_get_param_count", &api.method_get_param_count);
    all &= load_sym(h, "il2cpp_method_get_param", &api.method_get_param);
    all &= load_sym(h, "il2cpp_class_from_il2cpp_type", &api.class_from_il2cpp_type);
    all &= load_sym(h, "il2cpp_class_get_namespace", &api.class_get_namespace);
    all &= load_sym(h, "il2cpp_method_is_generic", &api.method_is_generic);
    all &= load_sym(h, "il2cpp_class_get_method_from_name", &api.class_get_method_from_name, false);
    all &= load_sym(h, "il2cpp_runtime_invoke", &api.runtime_invoke);
    all &= load_sym(h, "il2cpp_object_new", &api.object_new);
    all &= load_sym(h, "il2cpp_object_unbox", &api.object_unbox);
    all &= load_sym(h, "il2cpp_object_get_class", &api.object_get_class);
    all &= load_sym(h, "il2cpp_class_get_type", &api.class_get_type);
    all &= load_sym(h, "il2cpp_type_get_object", &api.type_get_object);
    all &= load_sym(h, "il2cpp_format_exception", &api.format_exception, false);
    load_sym(h, "il2cpp_thread_attach", &api.thread_attach, false);
    load_sym(h, "il2cpp_string_new", &api.string_new, false);
    api.ok = all;
    if (!all) nlog("load_api incomplete");
    return all;
}

Il2CppClass* find_class(const char* ns, const char* name) {
    if (!api.ok) return nullptr;
    Il2CppDomain* d = api.domain_get();
    if (!d) return nullptr;
    size_t n = 0;
    const Il2CppAssembly* const* asms = api.domain_get_assemblies(d, &n);
    if (!asms) return nullptr;
    for (size_t i = 0; i < n; i++) {
        const Il2CppImage* img = api.assembly_get_image(asms[i]);
        if (!img) continue;
        Il2CppClass* k = api.class_from_name(img, ns, name);
        if (k) return k;
    }
    return nullptr;
}

bool param_class_matches(Il2CppMethodInfo* m, uint32_t idx, const char* ns, const char* name) {
    if (!api.method_get_param || !api.class_from_il2cpp_type) return false;
    const Il2CppType* t = api.method_get_param(m, idx);
    if (!t) return false;
    Il2CppClass* k = api.class_from_il2cpp_type(t);
    if (!k) return false;
    const char* cn = api.class_get_name(k);
    if (!cn || std::strcmp(cn, name) != 0) return false;
    if (ns && api.class_get_namespace) {
        const char* cns = api.class_get_namespace(k);
        if (!cns || std::strcmp(cns, ns) != 0) return false;
    }
    return true;
}

// Finds a concrete method by name and parameter count. When p0_name is set,
// the first parameter's class must match too (needed for overloaded methods
// such as DiContainer.Resolve(BindingId), Resolve(InjectContext), Resolve(Type)).
Il2CppMethodInfo* find_method(Il2CppClass* k, const char* name, int argc,
                              const char* p0_ns = nullptr, const char* p0_name = nullptr) {
    for (Il2CppClass* c = k; c; c = api.class_get_parent(c)) {
        void* iter = nullptr;
        while (true) {
            Il2CppMethodInfo* m = (Il2CppMethodInfo*)api.class_get_methods(c, &iter);
            if (!m) break;
            const char* mn = api.method_get_name(m);
            if (!mn || std::strcmp(mn, name) != 0) continue;
            if (api.method_is_generic(m)) continue;
            if ((int)api.method_get_param_count(m) != argc) continue;
            if (p0_name && !param_class_matches(m, 0, p0_ns, p0_name)) continue;
            return m;
        }
    }
    return nullptr;
}

void log_method_target(const char* where, Il2CppMethodInfo* m) {
    if (!m) return;
    void* fn = *(void**)m;
    Dl_info di;
    std::memset(&di, 0, sizeof(di));
    if (fn && dladdr(fn, &di) && di.dli_fbase) {
        nlog("%s: fn=%p rva=0x%lx", where, fn,
             (unsigned long)((uintptr_t)fn - (uintptr_t)di.dli_fbase));
    } else {
        nlog("%s: fn=%p", where, fn);
    }
}

void log_exception(const char* where, Il2CppObject* exc) {
    if (!exc) return;
    char buf[512] = {0};
    if (api.format_exception) api.format_exception(exc, buf, sizeof(buf) - 1);
    nlog("%s exception: %s", where, buf);
}

Il2CppObject* invoke(Il2CppMethodInfo* m, void* obj, void** params, const char* where, bool* ok = nullptr) {
    if (ok) *ok = false;
    if (!m) { nlog("%s: method null", where); return nullptr; }
    Il2CppObject* exc = nullptr;
    Il2CppObject* res = api.runtime_invoke(m, obj, params, &exc);
    if (exc) { log_exception(where, exc); return nullptr; }
    if (ok) *ok = true;
    return res;
}

int unbox_int(Il2CppObject* o) {
    if (!o) return 0;
    return *(int*)api.object_unbox(o);
}

bool unbox_bool(Il2CppObject* o) {
    if (!o) return false;
    return *(bool*)api.object_unbox(o);
}

// ------------------------------------------------------------ game resolving

bool ensure_attached() {
    if (g_attached) return true;
    if (g_on_unity_thread) {
        g_attached = true;
        nlog("attach: on UnityMain (no attach needed)");
        return true;
    }
    nlog("attach: begin (attach_fn=%d)", api.thread_attach ? 1 : 0);
    if (api.thread_attach && api.domain_get) {
        Il2CppDomain* d = api.domain_get();
        nlog("attach: domain=%p", (void*)d);
        if (d) {
            void* th = api.thread_attach(d);
            nlog("attach: done thread=%p", th);
            g_attached = true;
        }
    }
    return g_attached;
}

bool g_resolve_logged = false;

// Always re-resolves the live game object graph. Cached pointers are never
// returned without checking because Loader.Reload / server state sync can
// swap ProjectContext/SharedController/ClientState/Player/Resources.
void* resolve_game(bool force = false) {
    uint64_t now = mono_ms();
    if (!force && g_controller && g_player && g_resources &&
        now - g_last_resolve_ms < 500) {
        return g_controller;
    }
    g_last_resolve_ms = now;
    bool verbose = !g_resolve_logged;
    if (!ensure_attached()) nlog("resolve: attach failed");

    if (verbose) nlog("resolve: finding ProjectContext");
    Il2CppClass* pc = find_class("Zenject", "ProjectContext");
    if (!pc) { nlog("resolve: ProjectContext class missing"); return g_controller; }
    if (verbose) nlog("resolve: invoking ProjectContext.Instance");
    Il2CppObject* inst = invoke(find_method(pc, "get_Instance", 0), nullptr, nullptr, "ProjectContext.Instance");
    if (!inst) { if (verbose) nlog("resolve: ProjectContext.Instance null"); return g_controller; }
    if (verbose) nlog("resolve: ProjectContext.Instance=%p", (void*)inst);
    Il2CppObject* container = invoke(find_method(api.object_get_class(inst), "get_Container", 0), inst, nullptr, "ProjectContext.Container");
    if (!container) { nlog("resolve: Container null"); return g_controller; }
    if (verbose) nlog("resolve: container=%p", (void*)container);

    Il2CppClass* ctx_k = find_class("Core.Common.Providers.Presenters", "ClientContext");
    if (!ctx_k) { nlog("ClientContext class missing"); return g_controller; }
    Il2CppObject* ctx = nullptr;
    {
        Il2CppClass* dc = api.object_get_class(container);
        Il2CppMethodInfo* resolve = find_method(dc, "Resolve", 1, "System", "Type");
        if (!resolve) { nlog("DiContainer.Resolve(Type) missing"); return g_controller; }
        if (verbose) log_method_target("resolve: DiContainer.Resolve(Type)", resolve);
        Il2CppObject* type_obj = api.type_get_object(api.class_get_type(ctx_k));
        if (!type_obj) { nlog("type_get_object failed"); return g_controller; }
        void* params[1] = { (void*)type_obj };
        if (verbose) nlog("resolve: DiContainer.Resolve(ClientContext)");
        ctx = invoke(resolve, container, params, "DiContainer.Resolve(ClientContext)");
    }
    if (!ctx) { nlog("resolve: ClientContext null"); return g_controller; }
    if (verbose) nlog("resolve: ctx=%p", (void*)ctx);

    Il2CppClass* ctx_cls = api.object_get_class(ctx);
    if (verbose) nlog("resolve: get_Logic");
    Il2CppObject* logic = invoke(find_method(ctx_cls, "get_Logic", 0), ctx, nullptr, "ClientContext.Logic");
    if (!logic) { nlog("resolve: Logic null"); return g_controller; }

    void* old_ctrl = g_controller, *old_pl = g_player, *old_res = g_resources;
    void* new_pl = nullptr, *new_res = nullptr;
    if (verbose) nlog("resolve: get_State");
    Il2CppObject* state = invoke(find_method(api.object_get_class(logic), "get_State", 0), logic, nullptr, "SharedController.State");
    if (state) {
        if (verbose) nlog("resolve: get_Player");
        Il2CppObject* player = invoke(find_method(api.object_get_class(state), "get_Player", 0), state, nullptr, "ClientState.Player");
        if (player) {
            new_pl = player;
            if (verbose) nlog("resolve: get_Resources");
            Il2CppObject* res = invoke(find_method(api.object_get_class(player), "get_Resources", 0), player, nullptr, "Player.Resources");
            if (res) new_res = res;
        }
    }
    if ((void*)logic != old_ctrl) {
        g_controller = logic;
        g_player = new_pl;
        g_resources = new_res;
        nlog("resolve: controller changed %p -> %p player=%p resources=%p",
             old_ctrl, (void*)logic, new_pl, new_res);
    } else {
        if (new_pl) g_player = new_pl;
        if (new_res) g_resources = new_res;
    }
    if (g_player != old_pl) nlog("resolve: player changed %p -> %p", old_pl, g_player);
    if (g_resources != old_res) nlog("resolve: resources changed %p -> %p", old_res, g_resources);

    if (g_controller && g_player && g_resources) {
        if (!g_resolve_logged) {
            nlog("resolved controller=%p player=%p resources=%p",
                 g_controller, g_player, g_resources);
            g_resolve_logged = true;
        }
        if (g_state != 2) g_state = 2;
    } else if (verbose) {
        nlog("resolve: incomplete controller=%p player=%p resources=%p",
             g_controller, g_player, g_resources);
    }
    return g_controller;
}

Il2CppObject* get_resources() {
    resolve_game();
    return (Il2CppObject*)g_resources;
}

int get_resource(int type) {
    Il2CppObject* dict = get_resources();
    if (!dict) return -1;
    Il2CppMethodInfo* get_item = find_method(api.object_get_class(dict), "get_Item", 1);
    if (!get_item) return -1;
    int key = type;
    void* params[1] = { &key };
    Il2CppObject* res = invoke(get_item, dict, params, "Resources.get_Item");
    return res ? unbox_int(res) : -1;
}

bool set_resource(int type, int amount) {
    Il2CppObject* dict = get_resources();
    if (!dict) { nlog("set_resource: resources null"); return false; }
    Il2CppClass* dk = api.object_get_class(dict);
    int key = type, val = amount;
    void* params[2] = { &key, &val };

    Il2CppMethodInfo* set_item = find_method(dk, "set_Item", 2);
    if (set_item) {
        nlog("set_resource: set_Item begin type=%d value=%d", type, amount);
        log_method_target("set_resource.set_Item", set_item);
        Il2CppObject* exc = nullptr;
        api.runtime_invoke(set_item, dict, params, &exc);
        bool ok = (exc == nullptr);
        if (!ok) log_exception("Resources.set_Item", exc);
        nlog("set_resource: set_Item done ok=%d", ok ? 1 : 0);
        if (ok) return true;
    } else {
        nlog("set_resource: set_Item not found");
    }
    Il2CppMethodInfo* add = find_method(dk, "Add", 2);
    if (add) {
        bool ok = false;
        nlog("set_resource: Add begin type=%d value=%d", type, amount);
        invoke(add, dict, params, "Resources.Add", &ok);
        nlog("set_resource: Add done ok=%d", ok ? 1 : 0);
        if (ok) return true;
    }
    return false;
}

// --------------------------------------------------------------- code patches

void log_maps_line(const char* tag, uintptr_t addr) {
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) { nlog("%s: maps open failed errno=%d", tag, errno); return; }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        unsigned long s = 0, e = 0;
        if (sscanf(line, "%lx-%lx", &s, &e) == 2 && addr >= s && addr < e) {
            size_t l = strlen(line);
            while (l && (line[l-1] == '\n' || line[l-1] == '\r')) line[--l] = 0;
            nlog("%s: %s", tag, line);
            break;
        }
    }
    fclose(f);
}

bool write_exec_bytes(void* fn, const void* bytes, size_t len, const char* label) {
    uint32_t orig[4] = { 0, 0, 0, 0 };
    uint32_t noww[4] = { 0, 0, 0, 0 };
    size_t show = len < sizeof(orig) ? len : sizeof(orig);
    memcpy(orig, fn, show);
    memcpy(noww, bytes, show);
    uintptr_t ps = (uintptr_t)sysconf(_SC_PAGESIZE);
    uintptr_t start = (uintptr_t)fn & ~(ps - 1);
    uintptr_t end = (((uintptr_t)fn + len) + ps - 1) & ~(ps - 1);
    size_t plen = (size_t)(end - start);

    nlog("patch: %s fn=%p orig=%08x %08x new=%08x %08x len=%zu", label, fn,
         orig[0], orig[1], noww[0], noww[1], len);
    log_maps_line("patch.before", (uintptr_t)fn);

    // 1) Preferred: write through /proc/self/mem. The kernel writes into the
    // private file mapping directly, so page permissions are never changed
    // (no RW window, no risk of leaving a code page non-executable).
    {
        int memfd = open("/proc/self/mem", O_RDWR | O_CLOEXEC);
        if (memfd >= 0) {
            errno = 0;
            ssize_t wr = pwrite(memfd, bytes, len, (off_t)(uintptr_t)fn);
            int werr = errno;
            uint32_t back[4] = { 0, 0, 0, 0 };
            ssize_t rd = -1;
            if (wr == (ssize_t)len) {
                rd = pread(memfd, back, len, (off_t)(uintptr_t)fn);
            }
            close(memfd);
            if (wr == (ssize_t)len && rd == (ssize_t)len &&
                memcmp(back, bytes, len) == 0) {
                __builtin___clear_cache((char*)fn, (char*)fn + len);
                nlog("patch: %s via /proc/self/mem OK", label);
                log_maps_line("patch.after", (uintptr_t)fn);
                return true;
            }
            nlog("patch: /proc/self/mem write failed %s wr=%zd rd=%zd errno=%d (%s) back=%08x %08x",
                 label, wr, rd, werr, strerror(werr), back[0], back[1]);
        } else {
            nlog("patch: open /proc/self/mem failed errno=%d (%s)", errno, strerror(errno));
        }
    }

    // 2) Fallback: RWX-first mprotect, write, then restore RX. Never drop X
    // before the write, because a failed restore would leave the whole page
    // non-executable and crash every function sharing the page.
    errno = 0;
    if (mprotect((void*)start, plen, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        int e = errno;
        nlog("patch: mprotect RWX failed %s errno=%d (%s)", label, e, strerror(e));
        return false;
    }
    memcpy(fn, bytes, len);
    __builtin___clear_cache((char*)fn, (char*)fn + len);
    errno = 0;
    if (mprotect((void*)start, plen, PROT_READ | PROT_EXEC) != 0) {
        int e = errno;
        nlog("patch: mprotect RX restore failed %s errno=%d (%s) (page left RWX)",
             label, e, strerror(e));
    }
    uint32_t back[4] = { 0, 0, 0, 0 };
    memcpy(back, fn, show);
    bool ok = memcmp(back, bytes, len) == 0;
    nlog("patch: %s via mprotect RWX fallback ok=%d back=%08x %08x",
         label, ok ? 1 : 0, back[0], back[1]);
    log_maps_line("patch.after", (uintptr_t)fn);
    return ok;
}

void* follow_thunks(Il2CppClass* k, const char* name, int argc) {
    if (!k) { nlog("patch: class null for %s/%d", name, argc); return nullptr; }
    Il2CppMethodInfo* m = find_method(k, name, argc);
    if (!m) { nlog("patch: %s/%d not found", name, argc); return nullptr; }
    void* fn = *(void**)m; // methodPointer is the first field of MethodInfo
    if (!fn) { nlog("patch: %s/%d has no methodPointer", name, argc); return nullptr; }

    // Follow ARM64 unconditional branch thunks (e.g. tail-call aliases) so we
    // never overwrite the first bytes of the method that follows a 4-byte thunk.
    for (int depth = 0; depth < 4; depth++) {
        uint32_t insn = 0;
        memcpy(&insn, fn, sizeof(insn));
        if ((insn & 0xFC000000u) != 0x14000000u) break;
        int32_t imm = (int32_t)(insn & 0x03FFFFFFu);
        if (imm & 0x02000000) imm |= (int32_t)0xFC000000u;
        void* target = (void*)((uintptr_t)fn + (intptr_t)imm * 4);
        nlog("patch: %s/%d thunk %p -> %p", name, argc, fn, target);
        fn = target;
    }
    return fn;
}

bool patch_method(Il2CppClass* k, const char* name, int argc, uint32_t w0, uint32_t w1) {
    void* fn = follow_thunks(k, name, argc);
    if (!fn) return false;
    char label[160];
    snprintf(label, sizeof(label), "%s/%d", name, argc);
    uint32_t insns[2] = { w0, w1 };
    return write_exec_bytes(fn, insns, sizeof(insns), label);
}

// Replaces the method entry with an absolute jump to target (via x16):
//   ldr x16, #8 ; br x16 ; .quad target
// 16 bytes total; only used on methods whose entry is at least that long.
bool patch_method_jump(Il2CppClass* k, const char* name, int argc, void* target) {
    void* fn = follow_thunks(k, name, argc);
    if (!fn) return false;
    struct {
        uint32_t ldr_x16_pc8; // 0x58000050 = ldr x16, [pc, #8]
        uint32_t br_x16;      // 0xD61F0200 = br x16
        uint64_t addr;
    } __attribute__((packed)) stub;
    stub.ldr_x16_pc8 = 0x58000050u;
    stub.br_x16 = 0xD61F0200u;
    stub.addr = (uint64_t)(uintptr_t)target;
    char label[192];
    snprintf(label, sizeof(label), "%s/%d->hook", name, argc);
    nlog("hook: %s/%d fn=%p -> %p", name, argc, fn, target);
    return write_exec_bytes(fn, &stub, sizeof(stub), label);
}

bool patch_bool(Il2CppClass* k, const char* name, int argc, bool value) {
    return patch_method(k, name, argc, value ? 0x52800020u : 0x52800000u, 0xD65F03C0u);
}

bool patch_int(Il2CppClass* k, const char* name, int argc, int value) {
    uint32_t imm = (uint32_t)(value & 0xFFFF);
    return patch_method(k, name, argc, 0x52800000u | (imm << 5), 0xD65F03C0u);
}

bool patch_void_noop(Il2CppClass* k, const char* name, int argc) {
    return patch_method(k, name, argc, 0xD65F03C0u, 0xD65F03C0u);
}

// Patches a get_SpawnPoints override to return 65535 on every call. The in-match
// spawn path reads/writes SpawnPoints through BaseUserInfo virtual slots 44/45
// (UnitsHelper.AddUnitToRandomPlace) and validates through slot 44
// (BattleField.IsEnoughSpawnPoints), so the getter is the single choke point.
// 65535 fits in a single movz, keeping the patch to 8 bytes; the base getter is
// itself only 8 bytes long right before set_SpawnPoints, so a 3-insn constant
// load would clobber the setter.
bool patch_spawn_points_getter(const char* ns, const char* cls, const char* tag,
                               uintptr_t expect_rva, uint32_t expect0, uint32_t expect1) {
    Il2CppClass* k = find_class(ns, cls);
    if (!k) { nlog("match_coins: %s class missing", tag); return false; }
    void* fn = follow_thunks(k, "get_SpawnPoints", 0);
    if (!fn) { nlog("match_coins: %s get_SpawnPoints/0 missing", tag); return false; }
    uintptr_t rva = g_il2cpp_base ? (uintptr_t)fn - g_il2cpp_base : 0;
    const uint32_t new0 = 0x529FFFE0u; // movz w0, #0xffff
    const uint32_t new1 = 0xD65F03C0u; // ret
    uint32_t cur0 = 0, cur1 = 0;
    memcpy(&cur0, fn, 4);
    memcpy(&cur1, (char*)fn + 4, 4);
    nlog("match_coins: %s class=%p fn=%p rva=0x%lx cur=%08x %08x expect_rva=0x%lx",
         tag, k, fn, (unsigned long)rva, cur0, cur1, (unsigned long)expect_rva);
    if (rva != expect_rva) {
        nlog("match_coins: %s rva mismatch -> refusing patch", tag);
        return false;
    }
    if (cur0 == new0 && cur1 == new1) {
        nlog("match_coins: %s already patched", tag);
        return true;
    }
    if (cur0 != expect0 || cur1 != expect1) {
        nlog("match_coins: %s original bytes mismatch expect=%08x %08x -> refusing patch",
             tag, expect0, expect1);
        return false;
    }
    uint32_t insns[2] = { new0, new1 };
    char label[128];
    snprintf(label, sizeof(label), "%s.get_SpawnPoints", tag);
    bool ok = write_exec_bytes(fn, insns, sizeof(insns), label);
    if (ok) {
        uint32_t back0 = 0, back1 = 0;
        memcpy(&back0, fn, 4);
        memcpy(&back1, (char*)fn + 4, 4);
        nlog("match_coins: %s back=%08x %08x (65535)", tag, back0, back1);
    }
    return ok;
}

// ------------------------------------------------------- reload interception
// These stubs are jumped to from patched game methods. They log the trigger
// into menu.log and neutralize the reload (or return null for dialog builders).

void hook_loader_reload(void* self) {
    nlog("[hook] Loader.Reload self=%p -> blocked", self);
}
void hook_loader_reload_update(void* self) {
    nlog("[hook] Loader.ReloadOnUpdate self=%p -> blocked", self);
}
void hook_loader_reload_sub(void* self) {
    nlog("[hook] Loader.ReloadOnUpdateSub self=%p -> blocked", self);
}
void hook_client_command_reload(void* self, void* args) {
    nlog("[hook] ClientCommands.Reload self=%p args=%p -> blocked", self, args);
}
void* hook_error_dialog(void* self, void* arg) {
    nlog("[hook] CriticalErrorDialog.Show*AndReload self=%p arg=%p -> blocked/null", self, arg);
    return nullptr;
}
void hook_on_controller_error(void* self, int code, void* msg, void* trace) {
    nlog("[hook] OnControllerError code=%d self=%p msg=%p trace=%p -> blocked", code, self, msg, trace);
}

void apply_reload_protection() {
    if (g_reload_protection) return;
    g_reload_protection = true;
    Il2CppClass* loader = find_class("Core", "Loader");
    Il2CppClass* cc = find_class("Server", "ClientCommands");
    Il2CppClass* dlg = find_class("UI.Views.Dialogs", "CriticalErrorDialogDisplayer");
    Il2CppClass* init = find_class("Initialization.InitializationTasks.Implementation", "SharedLogicInitializationTask");
    nlog("reload_protection: classes loader=%d cc=%d dlg=%d init=%d",
         loader ? 1 : 0, cc ? 1 : 0, dlg ? 1 : 0, init ? 1 : 0);
    int ok = 0, total = 0;
    if (loader) {
        total += 3;
        if (patch_method_jump(loader, "Reload", 0, (void*)&hook_loader_reload)) ok++;
        if (patch_method_jump(loader, "ReloadOnUpdate", 0, (void*)&hook_loader_reload_update)) ok++;
        if (patch_method_jump(loader, "ReloadOnUpdateSub", 0, (void*)&hook_loader_reload_sub)) ok++;
    }
    if (cc) {
        total++;
        if (patch_method_jump(cc, "<.ctor>b__9_0", 1, (void*)&hook_client_command_reload)) ok++;
    }
    if (dlg) {
        total += 5;
        if (patch_method_jump(dlg, "ShowErrorAndReload", 1, (void*)&hook_error_dialog)) ok++;
        if (patch_method_jump(dlg, "ShowInitializationErrorAndReload", 0, (void*)&hook_error_dialog)) ok++;
        if (patch_method_jump(dlg, "ShowSessionErrorAndReload", 0, (void*)&hook_error_dialog)) ok++;
        if (patch_method_jump(dlg, "ShowCdnErrorAndReload", 0, (void*)&hook_error_dialog)) ok++;
        if (patch_method_jump(dlg, "ShowServerOverloadedAndReload", 0, (void*)&hook_error_dialog)) ok++;
    }
    if (init) {
        total++;
        if (patch_method_jump(init, "OnControllerError", 3, (void*)&hook_on_controller_error)) ok++;
    }
    nlog("reload_protection: applied=%d/%d", ok, total);
}

// Forced-local execution for ServerActions.
//
// SharedController.BeforeEventProcess validates ServerActions and sends them
// to the server instead of executing them locally. The server then rejects
// modded state with CommonError, so card upgrades and BattleDone never commit.
// Context.Execute already contains the full local pipeline
// (GetValidator+Validate, PreExecute, Execute, ExecuteAsync, Task.Wait, state
// update), so the IsServerAction result branch is redirected to the existing
// local-success return at 0x6AD83F4:
//   6AD8350: 36000520  tbz w0, #0, 0x6AD83F4
// becomes
//   6AD8350: 14000029  b   0x6AD83F4
bool apply_local_action_bypass() {
    if (g_local_action_bypass) return true;
    Il2CppClass* sc = find_class("SharedLogic.Processing", "SharedController");
    if (!sc) {
        if (!g_bypass_wait_logged) {
            g_bypass_wait_logged = true;
            nlog("local_bypass: SharedController not ready yet");
        }
        return false;
    }
    void* fn = follow_thunks(sc, "BeforeEventProcess", 1);
    if (!fn) { nlog("local_bypass: BeforeEventProcess fn missing"); return false; }
    uintptr_t rva = g_il2cpp_base ? (uintptr_t)fn - g_il2cpp_base : 0;
    const uintptr_t site_off = 0x250; // 0x6AD8350 - 0x6AD8100
    const uintptr_t expect_rva = 0x6AD8100UL;
    const uint32_t expect_insn = 0x36000520u; // tbz w0,#0,0x6AD83F4
    const uint32_t forced_insn = 0x14000029u; // b 0x6AD83F4
    if (rva != expect_rva) {
        nlog("local_bypass: unexpected BeforeEventProcess rva=0x%lx fn=%p",
             (unsigned long)rva, fn);
        return false;
    }
    uint8_t* site = (uint8_t*)fn + site_off;
    uint32_t cur = 0;
    memcpy(&cur, site, sizeof(cur));
    nlog("local_bypass: fn=%p site=%p cur=%08x expect=%08x",
         fn, (void*)site, cur, expect_insn);
    if (cur == forced_insn) {
        g_local_action_bypass = true;
        return true;
    }
    if (cur != expect_insn) {
        nlog("local_bypass: instruction mismatch -> refusing patch");
        return false;
    }
    bool ok = write_exec_bytes(site, &forced_insn, sizeof(forced_insn),
                               "BeforeEventProcess.local_bypass");
    nlog("local_bypass: applied=%d", ok ? 1 : 0);
    if (ok) {
        uint32_t back = 0;
        memcpy(&back, site, sizeof(back));
        nlog("local_bypass: back=%08x (local branch forced)", back);
        g_local_action_bypass = true;
    }
    return ok;
}

void ensure_code_patches() {
    if (g_reload_protection && g_local_action_bypass) return;
    if (!api.ok) load_api();
    if (!api.ok) return;
    if (!g_reload_protection &&
        find_class("SharedLogic.Processing", "SharedController") &&
        find_class("Core", "Loader")) {
        apply_reload_protection();
    }
    if (!g_local_action_bypass) apply_local_action_bypass();
}

void apply_no_ads() {
    if (g_no_ads) return;
    Il2CppClass* ads = find_class("Ads", "AdsController");
    Il2CppClass* qa = find_class("SharedLogic.Requests", "AdsQa");
    // Reward-preserving no-ads: the game's own AdsQa.IsNoAdsActive(true) branch
    // inside AdsController.TryShowRewardedAd(ShowAdsData) fires
    // data.OnRewardReceived(placement, new EmptyAdInfo()) immediately and skips
    // the ad SDK. Interstitials are suppressed by returning false from both
    // TryShowInterstitialAd overloads.
    bool qa_ok = patch_bool(qa, "IsNoAdsActive", 1, true);
    bool c = patch_bool(ads, "TryShowInterstitialAd", 1, false);
    bool d = patch_bool(ads, "TryShowInterstitialAd", 2, false);
    g_no_ads = qa_ok || c || d;
    nlog("no_ads applied isNoAds=%d interstitial=%d/%d (rewarded kept reward-preserving)", qa_ok, c, d);
}

void apply_free_upgrades() {
    if (g_free_upgrades) return;
    Il2CppClass* info = find_class("UI.Views.UnitCards", "InfoCardButtonsViewModel");
    bool a = patch_int(info, "GetUpgradeCost", 0, 0);
    bool a2 = patch_bool(info, "GetIfUpgradeCoinsEnough", 0, true);
    Il2CppClass* sel = find_class("UI.Views.UnitCards.FoundCardMenu", "SelectedFoundUnitCardMenuViewModel");
    bool b = patch_int(sel, "GetUpgradeCost", 0, 0);
    bool c = patch_bool(sel, "GetIfEnoughCoinsFroUpgrade", 0, true);
    Il2CppClass* jok = find_class("UI.Views.Joker", "PurchaseConfirmationJokerCardsViewModel");
    bool d = patch_int(jok, "get_GoldUpgradeCost", 0, 0);
    bool e = patch_bool(jok, "GetIfUpgradeCoinsEnough", 0, true);
    bool f = patch_bool(jok, "get_IsUnitOrJokerCardsInsufficient", 0, false);
    g_free_upgrades = a || b || d;
    nlog("free upgrades infoCard=%d/%d selected=%d/%d joker=%d/%d/%d", a, a2, b, c, d, e, f);
}

void apply_pass_unlock() {
    if (g_pass_unlocked) return;
    Il2CppClass* k = find_class("SharedLogic.Requests.Festivals", "FestivalPremiumAbstract");
    if (!k) { nlog("pass: FestivalPremiumAbstract missing"); return; }
    bool a = patch_bool(k, "HasBought", 0, true);
    bool b = patch_bool(k, "HasBought", 1, true);
    bool c = patch_bool(k, "HasPremium", 1, true);
    g_pass_unlocked = a || b || c;
    nlog("pass unlock HasBought(0)=%d HasBought(1)=%d HasPremium(1)=%d", a, b, c);
}

// Unlimited in-match spawn coins. Every read of userInfo.SpawnPoints goes
// through one of these three virtual overrides:
//   BaseUserInfo.get_SpawnPoints         0x6B31AE0  (ldr w0,[x0,#0x84]; ret)
//   UserInfo.get_SpawnPoints             0x6B49D98  (SignalProp at +0x240)
//   TournamentUserInfo.get_SpawnPoints   0x6B4349C  (SignalProp at +0x2E0)
// Returning 65535 makes the UI show abundant coins, makes
// BattleField.IsEnoughSpawnPoints pass, and after each spawn the game's own
// "SpawnPoints = SpawnPoints - SpawnCost" write still happens but the next
// read returns 65535 again. Does not need the shared controller, so it can be
// applied at any time after il2cpp is loaded.
bool apply_unlimited_match_coins() {
    if (g_unlimited_match_coins) return true;
    if (!api.ok) load_api();
    if (!api.ok) { nlog("match_coins: api not ready"); return false; }
    bool base = patch_spawn_points_getter(
        "SharedLogic.MergeGame.Models.Interface", "BaseUserInfo", "BaseUserInfo",
        0x6B31AE0UL, 0xB9408400u, 0xD65F03C0u);
    bool user = patch_spawn_points_getter(
        "SharedLogic.MergeGame.Models.Implementation", "UserInfo", "UserInfo",
        0x6B49D98UL, 0xF81E0FFEu, 0xA9014FF4u);
    bool tour = patch_spawn_points_getter(
        "SharedLogic.MergeGame.Models.Implementation", "TournamentUserInfo", "TournamentUserInfo",
        0x6B4349CUL, 0xF81E0FFEu, 0xA9014FF4u);
    g_unlimited_match_coins = base && user && tour;
    nlog("match_coins: base=%d user=%d tournament=%d applied=%d",
         base ? 1 : 0, user ? 1 : 0, tour ? 1 : 0, g_unlimited_match_coins ? 1 : 0);
    return g_unlimited_match_coins;
}

void apply_free_spend() {
    if (g_free_spend) return;
    Il2CppClass* h = find_class("SharedLogic.Actions.Functions.Resources", "PlayerResourcesHelper");
    if (!h) { nlog("free spend: PlayerResourcesHelper missing"); return; }
    bool a = patch_void_noop(h, "SubtractResources", 3);
    g_free_spend = a;
    nlog("free spend SubtractResources=%d", a);
}

bool get_controller_time(long* out) {
    *out = 0;
    if (!g_controller) return false;
    bool ok = false;
    Il2CppObject* r = invoke(find_method(api.object_get_class((Il2CppObject*)g_controller), "GetTime", 0),
                             g_controller, nullptr, "SharedController.GetTime", &ok);
    if (!ok || !r) return false;
    *out = *(int64_t*)api.object_unbox(r);
    return true;
}

void commit_state_and_events(void* ctx, void* executor) {
    if (!ctx) return;
    bool c1 = false, c2 = false, c3 = false;
    Il2CppMethodInfo* cm = find_method(api.object_get_class((Il2CppObject*)ctx), "CommitChanges", 0);
    invoke(cm, ctx, nullptr, "Context.CommitChanges", &c1);
    void* events = g_controller ? *(void**)((char*)g_controller + 0x80) : nullptr;
    if (events) {
        invoke(find_method(api.object_get_class((Il2CppObject*)events), "EmitEvents", 0),
               events, nullptr, "ClientLogicEvents.EmitEvents", &c2);
    }
    if (executor) {
        invoke(find_method(api.object_get_class((Il2CppObject*)executor), "PostExecute", 0),
               executor, nullptr, "ActionExecutor.PostExecute", &c3);
    }
    nlog("commit: changes=%d events=%d post=%d", c1 ? 1 : 0, c2 ? 1 : 0, c3 ? 1 : 0);
}

// Runs the game's own AddResourcesAmountAction through
// SharedController.ProcessAction(action, listener=nullptr): BeforeEventProcess
// fills ID/time, validation runs, Context.Execute runs Execute(), State.Update
// fires signals, CommitChanges/ClientLogicEvents.EmitEvents/PostExecute follow.
bool add_resource_via_action(int type, int amount) {
    Il2CppClass* ak = find_class("SharedLogic.Actions.Cheats", "AddResourcesAmountAction");
    Il2CppClass* sc = find_class("SharedLogic.Processing", "SharedController");
    if (!ak || !sc || !g_controller) {
        nlog("add_action: missing classes ak=%d sc=%d ctrl=%d", ak ? 1 : 0, sc ? 1 : 0, g_controller ? 1 : 0);
        return false;
    }
    void* ctx = *(void**)((char*)g_controller + 0x50);
    void* state = ctx ? *(void**)((char*)ctx + 0x28) : nullptr;
    void* qa_time = ctx ? *(void**)((char*)ctx + 0x40) : nullptr;
    nlog("add_action: ctx=%p state=%p ctx+0x40=%p", ctx, state, qa_time);
    if (!ctx || !state) { nlog("add_action: Context/State null"); return false; }

    Il2CppObject* action = api.object_new(ak);
    if (!action) { nlog("add_action: alloc action failed"); return false; }
    int t = type, amt = amount;
    void* cargs[2] = { &t, &amt };
    bool ctor_ok = false;
    invoke(find_method(ak, ".ctor", 2), action, cargs, "AddResourcesAmountAction.ctor", &ctor_ok);
    if (!ctor_ok) { nlog("add_action: ctor failed"); return false; }
    nlog("add_action: action=%p id=%ld time=%ld type_off=%d amt_off=%d",
         action, *(long*)((char*)action + 0x20), *(long*)((char*)action + 0x10),
         *(int*)((char*)action + 0x30), *(int*)((char*)action + 0x34));

    Il2CppMethodInfo* pm = find_method(sc, "ProcessAction", 2);
    if (!pm) { nlog("add_action: ProcessAction missing"); return false; }
    log_method_target("add_action.ProcessAction", pm);
    void* pargs[2] = { (void*)action, nullptr };
    bool call_ok = false;
    Il2CppObject* res = invoke(pm, g_controller, pargs, "SharedController.ProcessAction", &call_ok);
    bool ok = call_ok && res && unbox_bool(res);
    nlog("add_action: ProcessAction call_ok=%d ret=%d id_after=%ld time_after=%ld",
         call_ok ? 1 : 0, ok ? 1 : 0,
         *(long*)((char*)action + 0x20), *(long*)((char*)action + 0x10));
    return ok;
}

struct ResourceChangeParamsLocal {
    int32_t reason;      // 0x00
    int32_t sub_reason1; // 0x04
    int32_t sub_reason2; // 0x08
    int32_t pad0;        // 0x0C
    void* bonus_sub_reason; // 0x10
    int32_t conversion_type; // 0x18
    int32_t pad1;        // 0x1C
    void* details;       // 0x20
    uint8_t skip_write_log; // 0x28
    uint8_t pad2[7];     // 0x29..0x2F
};

// Fallback: construct a StateWriteContext and call PlayerResourcesHelper.
// AddResources directly with OperationReason.Cheat (10000).
bool add_resource_via_helper(int type, int amount) {
    Il2CppClass* hk = find_class("SharedLogic.Actions.Functions.Resources", "PlayerResourcesHelper");
    Il2CppClass* swk = find_class("SharedLogic.Actions.Functions", "StateWriteContext");
    Il2CppClass* tsk = find_class("SharedLogic.Processing", "TimeStamp");
    if (!hk || !swk || !tsk || !g_controller) {
        nlog("add_helper: missing classes h=%d sw=%d ts=%d ctrl=%d",
             hk ? 1 : 0, swk ? 1 : 0, tsk ? 1 : 0, g_controller ? 1 : 0);
        return false;
    }
    void* ctx = *(void**)((char*)g_controller + 0x50);
    if (!ctx) { nlog("add_helper: Context null"); return false; }
    void* state = *(void**)((char*)ctx + 0x28);
    void* defs = *(void**)((char*)ctx + 0x18);
    void* qa = *(void**)((char*)ctx + 0x38);
    void* factory = *(void**)((char*)ctx + 0x48);
    void* event_provider = *(void**)((char*)ctx + 0x50);
    void* logger = *(void**)((char*)ctx + 0x58);
    void* api_provider = *(void**)((char*)g_controller + 0x48);
    nlog("add_helper: ctx=%p state=%p defs=%p qa=%p factory=%p api=%p evp=%p logger=%p",
         ctx, state, defs, qa, factory, api_provider, event_provider, logger);
    if (!state || !defs || !qa || !factory || !event_provider || !logger) {
        nlog("add_helper: one of context fields is null");
        return false;
    }

    long now = 0;
    get_controller_time(&now);
    Il2CppObject* ts = api.object_new(tsk);
    if (!ts) { nlog("add_helper: TimeStamp alloc failed"); return false; }
    void* ts_args[1] = { &now };
    bool ts_ok = false;
    invoke(find_method(tsk, ".ctor", 1), ts, ts_args, "TimeStamp.ctor", &ts_ok);
    if (!ts_ok) { nlog("add_helper: TimeStamp ctor failed"); return false; }

    Il2CppObject* swc = api.object_new(swk);
    if (!swc) { nlog("add_helper: StateWriteContext alloc failed"); return false; }
    void* sw_args[8] = { state, defs, qa, (void*)ts, factory, api_provider, event_provider, logger };
    bool sw_ok = false;
    invoke(find_method(swk, ".ctor", 8), swc, sw_args, "StateWriteContext.ctor", &sw_ok);
    if (!sw_ok) { nlog("add_helper: StateWriteContext ctor failed"); return false; }

    Il2CppObject* helper = api.object_new(hk);
    if (!helper) { nlog("add_helper: helper alloc failed"); return false; }
    void* h_args[1] = { (void*)swc };
    bool h_ok = false;
    invoke(find_method(hk, ".ctor", 1), helper, h_args, "PlayerResourcesHelper.ctor", &h_ok);
    if (!h_ok) { nlog("add_helper: helper ctor failed"); return false; }

    ResourceChangeParamsLocal prm;
    memset(&prm, 0, sizeof(prm));
    prm.reason = 10000; // OperationReason.Cheat
    prm.conversion_type = 0;
    prm.skip_write_log = 0;
    if (api.string_new) prm.bonus_sub_reason = api.string_new("None");
    int t = type, amt = amount;
    void* add_args[3] = { &t, &amt, &prm };
    bool add_ok = false;
    invoke(find_method(hk, "AddResources", 3), helper, add_args, "PlayerResourcesHelper.AddResources", &add_ok);
    nlog("add_helper: AddResources ok=%d type=%d amount=%d now=%ld", add_ok ? 1 : 0, type, amount, now);
    if (!add_ok) return false;
    commit_state_and_events(ctx, nullptr);
    return true;
}

// Keeps user-added resources above their floor after server state sync or a
// scene/state reload. Runs on Unity's main thread (posted from Java).
void maintain_resources() {
    bool any = false;
    for (int t = 0; t < 32; t++) if (g_floor[t] > 0) { any = true; break; }
    if (!any) return;
    resolve_game(false);
    if (!g_controller || !g_resources) return;
    uint64_t now = mono_ms();
    for (int t = 0; t < 32; t++) {
        int fl = g_floor[t];
        if (fl <= 0) continue;
        int cur = get_resource(t);
        if (cur < 0 || cur >= fl) continue;
        if (now - g_last_restore_ms[t] < 800) continue;
        g_last_restore_ms[t] = now;
        int delta = fl - cur;
        nlog("maintain: type=%d cur=%d floor=%d delta=%d restoring", t, cur, fl, delta);
        bool ok = add_resource_via_helper(t, delta);
        int after = get_resource(t);
        nlog("maintain: type=%d ok=%d after=%d floor=%d", t, ok ? 1 : 0, after, fl);
    }
}

// ------------------------------------------------------------------- JNI impl

bool ensure_ready() {
    if (!api.ok && g_state != 1) nlog("ensure_ready: begin api=%d state=%d", api.ok ? 1 : 0, g_state);
    install_signal_handlers();
    if (!api.ok) load_api();
    if (!api.ok) return false;
    if (g_state < 1) g_state = 1;
    resolve_game(true);
    ensure_code_patches();
    return g_controller != nullptr && g_resources != nullptr;
}

static void note_floor(int type, int after, int target) {
    if (after >= target && after > 0 && type >= 0 && type < 32) {
        if (after > g_floor[type]) g_floor[type] = after;
        nlog("floor: type=%d floor=%d", type, g_floor[type]);
    }
}

} // namespace

extern "C" {

JNIEXPORT void JNICALL Java_com_modmenu_Native_nMarkUnityThread(JNIEnv*, jclass) {
    g_on_unity_thread = true;
}

JNIEXPORT jboolean JNICALL Java_com_modmenu_Native_nInit(JNIEnv*, jclass) {
    std::lock_guard<std::mutex> lk(g_lock);
    if (g_booted) return JNI_TRUE;
    g_booted = true;
    nlog("native init requested");
    ensure_code_patches();
    return JNI_TRUE;
}

JNIEXPORT void JNICALL Java_com_modmenu_Native_nSetLogPath(JNIEnv* env, jclass, jstring path) {
    if (!path) return;
    const char* s = env->GetStringUTFChars(path, nullptr);
    if (s) {
        std::lock_guard<std::mutex> lk(g_lock);
        g_log_path = s;
        if (g_log_fd >= 0) { close(g_log_fd); g_log_fd = -1; }
        LOGI("log path set: %s", s);
        env->ReleaseStringUTFChars(path, s);
    }
}

JNIEXPORT void JNICALL Java_com_modmenu_Native_nSetLogFd(JNIEnv*, jclass, jint fd) {
    if (fd < 0) return;
    int d = dup(fd);
    if (d < 0) return;
    std::lock_guard<std::mutex> lk(g_lock);
    if (g_log_fd >= 0) close(g_log_fd);
    g_log_fd = d;
    g_log_path.clear();
    install_signal_handlers();
    nlog("native log fd attached (dup=%d)", d);
}

JNIEXPORT jint JNICALL Java_com_modmenu_Native_nState(JNIEnv*, jclass) {
    return g_state;
}

JNIEXPORT jstring JNICALL Java_com_modmenu_Native_nDiag(JNIEnv* env, jclass) {
    char buf[512];
    {
        std::lock_guard<std::mutex> lk(g_lock);
        bool ready = ensure_ready();
        int gold = ready ? get_resource(1) : -1;
        int hard = ready ? get_resource(2) : -1;
        int floors = 0;
        for (int i = 0; i < 32; i++) if (g_floor[i] > 0) floors++;
        snprintf(buf, sizeof(buf), "api=%d ctrl=%d gold=%d gems=%d floors=%d prot=%d coins=%d",
                 api.ok ? 1 : 0, g_controller ? 1 : 0, gold, hard, floors,
                 g_reload_protection ? 1 : 0, g_unlimited_match_coins ? 1 : 0);
        nlog("diag: %s", buf);
    }
    return env->NewStringUTF(buf);
}

JNIEXPORT void JNICALL Java_com_modmenu_Native_nMaintain(JNIEnv*, jclass) {
    std::lock_guard<std::mutex> lk(g_lock);
    ensure_code_patches();
    maintain_resources();
}

JNIEXPORT jint JNICALL Java_com_modmenu_Native_nAddResource(JNIEnv*, jclass, jint type, jint amount) {
    std::lock_guard<std::mutex> lk(g_lock);
    if (!ensure_ready()) { nlog("add_resource: not ready"); return -1; }
    int before = get_resource(type);
    if (before < 0) before = 0;
    int target = before + amount;
    nlog("add_resource: type=%d amount=%d before=%d target=%d", type, amount, before, target);

    int after = get_resource(type);
    if (amount > 0) {
        // 1) Game-native action pipeline (fires DictionarySignalProp signals).
        nlog("add_resource: stage1 action pipeline");
        bool act_ok = add_resource_via_action(type, amount);
        after = get_resource(type);
        nlog("add_resource: stage1 action_ok=%d after=%d", act_ok ? 1 : 0, after);
        if (after >= target) {
            note_floor(type, after, target);
            nlog("add_resource: DONE via action type=%d before=%d after=%d", type, before, after);
            return after;
        }

        // 2) Direct PlayerResourcesHelper.AddResources with StateWriteContext.
        nlog("add_resource: stage2 helper AddResources");
        bool help_ok = add_resource_via_helper(type, amount);
        after = get_resource(type);
        nlog("add_resource: stage2 helper_ok=%d after=%d", help_ok ? 1 : 0, after);
        if (after >= target) {
            note_floor(type, after, target);
            nlog("add_resource: DONE via helper type=%d before=%d after=%d", type, before, after);
            return after;
        }
    }

    // 3) Last resort: direct dictionary write (value only, no signals).
    nlog("add_resource: stage3 direct set_Item target=%d", target);
    bool direct = set_resource(type, target);
    after = get_resource(type);
    nlog("add_resource: stage3 direct=%d after=%d result=%s", direct ? 1 : 0, after,
         after >= target ? "OK" : "FAILED");
    note_floor(type, after, target);
    return after >= 0 ? after : -4;
}

JNIEXPORT jint JNICALL Java_com_modmenu_Native_nSetCheat(JNIEnv*, jclass, jint id, jboolean on) {
    std::lock_guard<std::mutex> lk(g_lock);
    if (!on) return 1;
    // Match coins only patches static il2cpp method bodies, so it does not
    // depend on SharedController/Player being resolved yet.
    if (id == 3) {
        bool ok = apply_unlimited_match_coins();
        nlog("cheat 3 match_coins: applied=%d", ok ? 1 : 0);
        return ok ? 1 : 0;
    }
    if (!ensure_ready()) { nlog("cheat %d: not ready", id); return -1; }
    switch (id) {
        case 0: apply_no_ads(); return g_no_ads ? 1 : 0;
        case 1: apply_free_upgrades(); return g_free_upgrades ? 1 : 0;
        case 2: apply_pass_unlock(); return g_pass_unlocked ? 1 : 0;
        case 4: apply_free_spend(); return g_free_spend ? 1 : 0;
        default: return -2;
    }
}

} // extern "C"

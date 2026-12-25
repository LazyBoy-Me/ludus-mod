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

// ------------------------------------------ unlimited in-match spawn coins
// SpawnPoints is read through the virtual getter overridden by the concrete
// battle user models:
//   BaseUserInfo.get_SpawnPoints         0x6B31AE0  (ldr w0,[x0,#0x84]; ret)
//   UserInfo.get_SpawnPoints             0x6B49D98  (SignalProp at +0x240)
//   TournamentUserInfo.get_SpawnPoints   0x6B4349C  (SignalProp at +0x2E0)
// Only the two concrete overrides are replaced, with C++ hooks that return
// 65535 solely for the local player's instance and otherwise reproduce the
// original getter (read SignalProp<int>.Value at prop+0x18). BaseUserInfo is
// deliberately left untouched: its 8-byte getter sits directly before its
// setter and cannot hold a 16-byte jump, and patching it globally would also
// affect any other BaseUserInfo-based instance.
//
// Local identity = concrete model's UserIdProp (string at prop+0x18) equals
// the authenticated local user id, and BotProp is not true. Local id is read
// from SharedController._processing (ProcessingManager.UserId) or
// Initialization.Config.Instance.State.UserAuthInfo.UserId. If local id is
// unresolved, the original value is returned (never 65535 blindly).
constexpr int kUnlimitedSpawnPoints = 65535;
constexpr int kMaxUidChars = 128;

std::mutex g_uid_lock;
uint16_t g_local_uid[kMaxUidChars];
int g_local_uid_len = 0;
uint64_t g_uid_last_check_ms = 0;
uint64_t g_uid_wait_log_ms = 0;

std::mutex g_coin_log_lock;
struct CoinHookSeen {
    void* self;
    int cls_id;
    uint32_t calls;
    int last_valid;
    int last_local;
    int last_bot;
    int32_t last_orig;
    int32_t last_ret;
};
CoinHookSeen g_coin_seen[32];
int g_coin_seen_n = 0;
uint32_t g_coin_hook_logs = 0;

int uid_string_len(const void* s) {
    if (!s) return -1;
    int len = *(const int32_t*)((const char*)s + 0x10);
    if (len < 0 || len > 4096) return -1;
    return len;
}

void uid_to_ascii(const uint16_t* u, int len, char* out, size_t cap) {
    if (!out || cap == 0) return;
    size_t j = 0;
    if (!u || len <= 0) { out[0] = 0; return; }
    for (int i = 0; i < len && j + 1 < cap; i++) {
        uint16_t c = u[i];
        out[j++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
    }
    out[j] = 0;
}

// Reads IL2CPP string layout: length int32 at +0x10, UTF-16 chars at +0x14.
bool read_uid_string(void* s, uint16_t* out, int* out_len) {
    if (!s || !out || !out_len) return false;
    int len = uid_string_len(s);
    if (len <= 0) return false;
    if (len > kMaxUidChars) len = kMaxUidChars;
    memcpy(out, (const char*)s + 0x14, (size_t)len * 2);
    *out_len = len;
    return true;
}

bool has_local_uid() {
    std::lock_guard<std::mutex> lk(g_uid_lock);
    return g_local_uid_len > 0;
}

// Resolve/caches the local player's UserId. Safe to call from the Unity main
// thread; hooks themselves only read the cached UTF-16 copy under a mutex.
bool refresh_local_user_id(bool force) {
    if (!api.ok) load_api();
    if (!api.ok) return false;
    uint64_t now = mono_ms();
    bool have = has_local_uid();
    uint64_t interval = have ? 10000ULL : 500ULL;
    if (!force && now - g_uid_last_check_ms < interval) return have;
    g_uid_last_check_ms = now;

    uint16_t uid[kMaxUidChars];
    int uid_len = 0;
    const char* source = nullptr;

    // 1) Initialization.Config.Instance.UserAuthInfo.UserId (safe static
    //    config; invoke the property so lazy _state creation still runs).
    if (ensure_attached()) {
        Il2CppClass* cfg_k = find_class("Initialization", "Config");
        Il2CppMethodInfo* gi = cfg_k ? find_method(cfg_k, "get_Instance", 0) : nullptr;
        Il2CppObject* cfg = gi ? invoke(gi, nullptr, nullptr, "Config.get_Instance") : nullptr;
        Il2CppMethodInfo* ga = (cfg && cfg_k) ? find_method(cfg_k, "get_UserAuthInfo", 0) : nullptr;
        Il2CppObject* auth = ga ? invoke(ga, cfg, nullptr, "Config.get_UserAuthInfo") : nullptr;
        void* s = auth ? *(void**)((char*)auth + 0x10) : nullptr;
        if (read_uid_string(s, uid, &uid_len)) source = "config";
    }

    // 2) Fallback: SharedController._processing (+0x40) -> ProcessingManager.UserId (+0x50).
    //    Re-resolve first so a stale cached controller pointer is never dereferenced.
    if (!source && ensure_attached()) {
        resolve_game(false);
        void* ctrl = g_controller;
        if (ctrl) {
            void* pm = *(void**)((char*)ctrl + 0x40);
            void* s = pm ? *(void**)((char*)pm + 0x50) : nullptr;
            if (read_uid_string(s, uid, &uid_len)) source = "processing";
        }
    }

    if (!source) {
        if (force || (have == false && now - g_uid_wait_log_ms > 10000)) {
            g_uid_wait_log_ms = now;
            nlog("match_coins: local uid not ready yet (will retry)");
        }
        return have;
    }

    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(g_uid_lock);
        if (uid_len != g_local_uid_len ||
            memcmp(uid, g_local_uid, (size_t)uid_len * 2) != 0) {
            memcpy(g_local_uid, uid, (size_t)uid_len * 2);
            g_local_uid_len = uid_len;
            changed = true;
        }
    }
    if (changed || force) {
        char txt[kMaxUidChars + 1];
        uid_to_ascii(uid, uid_len, txt, sizeof(txt));
        nlog("match_coins: local uid source=%s len=%d uid=\"%s\"%s",
             source, uid_len, txt, changed ? " (updated)" : "");
    }
    return true;
}

struct CoinSelfInfo {
    void* bot_prop;
    int bot;
    void* uid_prop;
    void* uid_str;
    int uid_len;
    bool local;
};

void coin_check_self(void* self, int user_id_off, int bot_off, CoinSelfInfo* out) {
    memset(out, 0, sizeof(*out));
    if (!self) return;
    out->bot_prop = *(void**)((char*)self + bot_off);
    out->bot = (out->bot_prop && *(uint8_t*)((char*)out->bot_prop + 0x18) != 0) ? 1 : 0;
    out->uid_prop = *(void**)((char*)self + user_id_off);
    out->uid_str = out->uid_prop ? *(void**)((char*)out->uid_prop + 0x18) : nullptr;
    out->uid_len = out->uid_str ? uid_string_len(out->uid_str) : -1;
    if (out->bot) return;

    uint16_t local[kMaxUidChars];
    int local_len = 0;
    {
        std::lock_guard<std::mutex> lk(g_uid_lock);
        local_len = g_local_uid_len;
        if (local_len > 0) memcpy(local, g_local_uid, (size_t)local_len * 2);
    }
    if (local_len <= 0 || out->uid_len != local_len || out->uid_len <= 0) return;
    out->local = memcmp((const char*)out->uid_str + 0x14, local,
                        (size_t)local_len * 2) == 0;
}

int32_t spawn_points_hook_impl(void* self, int cls_id, int user_id_off,
                               int bot_off, int prop_off) {
    const char* cls_name = cls_id == 0 ? "UserInfo" : "TournamentUserInfo";
    CoinSelfInfo ci;
    coin_check_self(self, user_id_off, bot_off, &ci);

    void* prop = self ? *(void**)((char*)self + prop_off) : nullptr;
    int32_t original = prop ? *(int32_t*)((char*)prop + 0x18) : 0;
    int32_t ret;
    const char* verdict;
    if (ci.local) {
        ret = kUnlimitedSpawnPoints;
        verdict = "local";
    } else {
        ret = original;
        verdict = ci.bot ? "bot" : "opponent/other";
    }

    bool logit = false;
    uint32_t calls = 0;
    {
        std::lock_guard<std::mutex> lk(g_coin_log_lock);
        int found = -1;
        for (int i = 0; i < g_coin_seen_n; i++) {
            if (g_coin_seen[i].self == self && g_coin_seen[i].cls_id == cls_id) {
                found = i;
                break;
            }
        }
        bool fresh = false;
        bool changed = false;
        if (found < 0 && g_coin_seen_n < 32) {
            found = g_coin_seen_n++;
            memset(&g_coin_seen[found], 0, sizeof(g_coin_seen[found]));
            g_coin_seen[found].self = self;
            g_coin_seen[found].cls_id = cls_id;
            fresh = true;
        }
        if (found >= 0) {
            CoinHookSeen& s = g_coin_seen[found];
            s.calls++;
            calls = s.calls;
            if (!fresh) {
                changed = (s.last_valid == 0 || s.last_local != (ci.local ? 1 : 0) ||
                           s.last_bot != ci.bot || s.last_orig != original ||
                           s.last_ret != ret);
            }
            if (fresh || changed || calls <= 10 || (calls % 200) == 0) {
                if (g_coin_hook_logs < 160 || changed || (calls % 1000) == 0) {
                    logit = true;
                    g_coin_hook_logs++;
                }
            }
            s.last_valid = 1;
            s.last_local = ci.local ? 1 : 0;
            s.last_bot = ci.bot;
            s.last_orig = original;
            s.last_ret = ret;
        } else {
            // Table full: keep a sparse trace instead of going silent.
            static uint32_t overflow_calls = 0;
            overflow_calls++;
            calls = overflow_calls;
            logit = (overflow_calls <= 10 || (overflow_calls % 1000) == 0);
        }
    }
    if (logit) {
        char local_txt[kMaxUidChars + 1];
        local_txt[0] = 0;
        {
            std::lock_guard<std::mutex> lk(g_uid_lock);
            if (g_local_uid_len > 0)
                uid_to_ascii(g_local_uid, g_local_uid_len, local_txt, sizeof(local_txt));
        }
        char self_txt[kMaxUidChars + 1];
        self_txt[0] = 0;
        if (ci.uid_str && ci.uid_len > 0) {
            uid_to_ascii((const uint16_t*)((const char*)ci.uid_str + 0x14),
                         ci.uid_len, self_txt, sizeof(self_txt));
        }
        nlog("match_coins_hook: [%llu] %s self=%p bot=%d uid_len=%d self_uid=\"%s\" "
             "local_uid=\"%s\" prop=%p orig=%d -> %s ret=%d calls=%u",
             (unsigned long long)mono_ms(), cls_name, self, ci.bot, ci.uid_len,
             self_txt, local_txt, prop, original, verdict, ret, calls);
    }
    return ret;
}

int32_t hook_userinfo_spawn_points(void* self) {
    return spawn_points_hook_impl(self, 0, 0x1B0, 0x218, 0x240);
}

int32_t hook_tournament_spawn_points(void* self) {
    return spawn_points_hook_impl(self, 1, 0x250, 0x2B8, 0x2E0);
}

bool patch_spawn_points_hook(const char* cls_name, const char* tag,
                             uintptr_t expect_rva, void* target,
                             int user_id_off, int bot_off, int prop_off) {
    Il2CppClass* k = find_class("SharedLogic.MergeGame.Models.Implementation", cls_name);
    if (!k) { nlog("match_coins: %s class missing", tag); return false; }
    void* fn = follow_thunks(k, "get_SpawnPoints", 0);
    if (!fn) { nlog("match_coins: %s get_SpawnPoints/0 missing", tag); return false; }
    uintptr_t rva = g_il2cpp_base ? (uintptr_t)fn - g_il2cpp_base : 0;
    uint32_t cur[4] = { 0, 0, 0, 0 };
    memcpy(cur, fn, sizeof(cur));
    struct {
        uint32_t ldr_x16_pc8; // 0x58000050 = ldr x16, [pc, #8]
        uint32_t br_x16;      // 0xD61F0200 = br x16
        uint64_t addr;
    } __attribute__((packed)) stub;
    stub.ldr_x16_pc8 = 0x58000050u;
    stub.br_x16 = 0xD61F0200u;
    stub.addr = (uint64_t)(uintptr_t)target;

    nlog("match_coins: %s class=%p fn=%p rva=0x%lx cur=%08x %08x %08x %08x expect_rva=0x%lx",
         tag, k, fn, (unsigned long)rva, cur[0], cur[1], cur[2], cur[3],
         (unsigned long)expect_rva);
    if (rva != expect_rva) {
        nlog("match_coins: %s rva mismatch -> refusing patch", tag);
        return false;
    }
    if (cur[0] == stub.ldr_x16_pc8 && cur[1] == stub.br_x16 &&
        memcmp(&cur[2], &stub.addr, sizeof(stub.addr)) == 0) {
        nlog("match_coins: %s already hooked -> %p", tag, target);
        return true;
    }
    const uint32_t expect0 = 0xF81E0FFEu; // str x30, [sp, #-0x20]!
    const uint32_t expect1 = 0xA9014FF4u; // stp x20, x19, [sp, #0x10]
    if (cur[0] != expect0 || cur[1] != expect1) {
        nlog("match_coins: %s prologue mismatch expect=%08x %08x -> refusing patch",
             tag, expect0, expect1);
        return false;
    }
    char label[144];
    snprintf(label, sizeof(label), "%s.get_SpawnPoints->hook", tag);
    bool ok = write_exec_bytes(fn, &stub, sizeof(stub), label);
    if (ok) {
        uint32_t back[4] = { 0, 0, 0, 0 };
        memcpy(back, fn, sizeof(back));
        nlog("match_coins: %s back=%08x %08x -> %p (local only; uid@+0x%x bot@+0x%x prop@+0x%x)",
             tag, back[0], back[1], target, user_id_off, bot_off, prop_off);
    }
    return ok;
}

// ------------------------------------------------------ mod-15 diagnostics
// Temporary tracing trampolines for the battle action/state/reload pipeline.
// Every hook verifies the live method RVA and its first 4 instructions before
// patching, logs to menu.log, then replays those 4 instructions and jumps back
// to method+0x10. No game behavior is changed by these hooks.

extern "C" {
uintptr_t g_diag_page_c8fd000 = 0;
uintptr_t g_diag_page_c904000 = 0;
uintptr_t g_diag_page_c90a000 = 0;
uintptr_t g_diag_resume_try_update = 0;
uintptr_t g_diag_resume_update = 0;
uintptr_t g_diag_resume_msg_recv = 0;
uintptr_t g_diag_resume_process_action = 0;
uintptr_t g_diag_resume_send_validated = 0;
uintptr_t g_diag_resume_apply_action = 0;
uintptr_t g_diag_resume_battle_fatal = 0;
uintptr_t g_diag_resume_reconnect_ui = 0;
uintptr_t g_diag_resume_init_socket = 0;
uintptr_t g_diag_resume_enough_sp = 0;
uintptr_t g_diag_resume_loader_reload = 0;
uintptr_t g_diag_resume_loader_reload_update = 0;
uintptr_t g_diag_resume_userinfo_set_sp = 0;
uintptr_t g_diag_resume_tour_set_sp = 0;
}

#define DIAG_SAVE_ARGS() \
    "stp x29, x30, [sp, #-0x10]!\n" \
    "mov x29, sp\n" \
    "stp x0, x1, [sp, #-0x10]!\n" \
    "stp x2, x3, [sp, #-0x10]!\n" \
    "stp x4, x5, [sp, #-0x10]!\n" \
    "stp x6, x7, [sp, #-0x10]!\n" \
    "stp x8, x9, [sp, #-0x10]!\n"
#define DIAG_RESTORE_ARGS() \
    "ldp x8, x9, [sp], #0x10\n" \
    "ldp x6, x7, [sp], #0x10\n" \
    "ldp x4, x5, [sp], #0x10\n" \
    "ldp x2, x3, [sp], #0x10\n" \
    "ldp x0, x1, [sp], #0x10\n" \
    "ldp x29, x30, [sp], #0x10\n"
#define DIAG_LOAD_GLOBAL(reg, sym) \
    "adrp " reg ", :got:" #sym "\n" \
    "ldr " reg ", [" reg ", #:got_lo12:" #sym "]\n" \
    "ldr " reg ", [" reg "]\n"
#define DIAG_JUMP(sym) \
    DIAG_LOAD_GLOBAL("x16", sym) \
    "br x16\n"

// mod-16: suppress the server-rejection resync for the local player's
// SpawnUnitAction only. MessageReceived arms a short, object-targeted window
// when it sees a rejected local SpawnUnitAction response; TryUpdateState
// consumes that window and returns without rebuilding battle state from the
// server (which would roll back locally predicted extra units).
std::mutex g_suppress_lock;
void* g_suppress_self = nullptr;
uint64_t g_suppress_until_ms = 0;
uint32_t g_suppress_armed = 0;
uint32_t g_suppress_skipped = 0;
uint64_t g_suppress_last_log_ms = 0;

extern "C" __attribute__((naked, noinline)) void hook_diag_try_update_state() {
    asm volatile(
        DIAG_SAVE_ARGS()
        "bl diag_pre_try_update\n"
        "mov w17, w0\n"
        DIAG_RESTORE_ARGS()
        "cbnz w17, 1f\n"
        "str x30, [sp, #-0x40]!\n"
        "stp x24, x23, [sp, #0x10]\n"
        "stp x22, x21, [sp, #0x20]\n"
        "stp x20, x19, [sp, #0x30]\n"
        DIAG_JUMP(g_diag_resume_try_update)
        "1:\n"
        "ret\n"
    );
}

extern "C" __attribute__((naked, noinline)) void hook_diag_update_state() {
    asm volatile(
        DIAG_SAVE_ARGS()
        "bl diag_log_update\n"
        DIAG_RESTORE_ARGS()
        "stp x30, x23, [sp, #-0x30]!\n"
        "stp x22, x21, [sp, #0x10]\n"
        "stp x20, x19, [sp, #0x20]\n"
        DIAG_LOAD_GLOBAL("x16", g_diag_page_c8fd000)
        "mov x19, x16\n"
        DIAG_JUMP(g_diag_resume_update)
    );
}

extern "C" __attribute__((naked, noinline)) void hook_diag_message_received() {
    asm volatile(
        DIAG_SAVE_ARGS()
        "bl diag_log_msg_recv\n"
        DIAG_RESTORE_ARGS()
        "sub sp, sp, #0x30\n"
        "stp x30, x21, [sp, #0x10]\n"
        "stp x20, x19, [sp, #0x20]\n"
        DIAG_LOAD_GLOBAL("x16", g_diag_page_c8fd000)
        "mov x21, x16\n"
        DIAG_JUMP(g_diag_resume_msg_recv)
    );
}

extern "C" __attribute__((naked, noinline)) void hook_diag_process_action() {
    asm volatile(
        DIAG_SAVE_ARGS()
        "bl diag_log_process_action\n"
        DIAG_RESTORE_ARGS()
        "str x30, [sp, #-0x40]!\n"
        "stp x24, x23, [sp, #0x10]\n"
        "stp x22, x21, [sp, #0x20]\n"
        "stp x20, x19, [sp, #0x30]\n"
        DIAG_JUMP(g_diag_resume_process_action)
    );
}

extern "C" __attribute__((naked, noinline)) void hook_diag_send_validated() {
    asm volatile(
        DIAG_SAVE_ARGS()
        "bl diag_log_send_validated\n"
        DIAG_RESTORE_ARGS()
        "sub sp, sp, #0x40\n"
        "stp x30, x23, [sp, #0x10]\n"
        "stp x22, x21, [sp, #0x20]\n"
        "stp x20, x19, [sp, #0x30]\n"
        DIAG_JUMP(g_diag_resume_send_validated)
    );
}

extern "C" __attribute__((naked, noinline)) void hook_diag_apply_action() {
    asm volatile(
        DIAG_SAVE_ARGS()
        "bl diag_log_apply_action\n"
        DIAG_RESTORE_ARGS()
        "sub sp, sp, #0x50\n"
        "str x30, [sp, #0x20]\n"
        "stp x22, x21, [sp, #0x30]\n"
        "stp x20, x19, [sp, #0x40]\n"
        DIAG_JUMP(g_diag_resume_apply_action)
    );
}

extern "C" __attribute__((naked, noinline)) void hook_diag_battle_fatal() {
    asm volatile(
        DIAG_SAVE_ARGS()
        "bl diag_log_battle_fatal\n"
        DIAG_RESTORE_ARGS()
        "stp x30, x23, [sp, #-0x30]!\n"
        "stp x22, x21, [sp, #0x10]\n"
        "stp x20, x19, [sp, #0x20]\n"
        DIAG_LOAD_GLOBAL("x16", g_diag_page_c8fd000)
        "mov x22, x16\n"
        DIAG_JUMP(g_diag_resume_battle_fatal)
    );
}

extern "C" __attribute__((naked, noinline)) void hook_diag_reconnect_ui() {
    asm volatile(
        DIAG_SAVE_ARGS()
        "bl diag_log_reconnect_ui\n"
        DIAG_RESTORE_ARGS()
        "stp x30, x21, [sp, #-0x20]!\n"
        "stp x20, x19, [sp, #0x10]\n"
        DIAG_LOAD_GLOBAL("x16", g_diag_page_c8fd000)
        "mov x20, x16\n"
        "mov x19, x0\n"
        DIAG_JUMP(g_diag_resume_reconnect_ui)
    );
}

extern "C" __attribute__((naked, noinline)) void hook_diag_init_socket() {
    asm volatile(
        DIAG_SAVE_ARGS()
        "bl diag_log_init_socket\n"
        DIAG_RESTORE_ARGS()
        "sub sp, sp, #0x80\n"
        "str x30, [sp, #0x20]\n"
        "stp x28, x27, [sp, #0x30]\n"
        "stp x26, x25, [sp, #0x40]\n"
        DIAG_JUMP(g_diag_resume_init_socket)
    );
}

extern "C" __attribute__((naked, noinline)) void hook_diag_enough_sp() {
    asm volatile(
        DIAG_SAVE_ARGS()
        "bl diag_log_enough_sp\n"
        DIAG_RESTORE_ARGS()
        "sub sp, sp, #0x70\n"
        "str x30, [sp, #0x40]\n"
        "stp x22, x21, [sp, #0x50]\n"
        "stp x20, x19, [sp, #0x60]\n"
        DIAG_JUMP(g_diag_resume_enough_sp)
    );
}

extern "C" __attribute__((naked, noinline)) void hook_diag_loader_reload() {
    asm volatile(
        DIAG_SAVE_ARGS()
        "bl diag_log_loader_reload\n"
        DIAG_RESTORE_ARGS()
        "sub sp, sp, #0x40\n"
        "stp x30, x23, [sp, #0x10]\n"
        "stp x22, x21, [sp, #0x20]\n"
        "stp x20, x19, [sp, #0x30]\n"
        DIAG_JUMP(g_diag_resume_loader_reload)
    );
}

extern "C" __attribute__((naked, noinline)) void hook_diag_loader_reload_update() {
    asm volatile(
        DIAG_SAVE_ARGS()
        "bl diag_log_loader_reload_update\n"
        DIAG_RESTORE_ARGS()
        "str x30, [sp, #-0x30]!\n"
        "stp x22, x21, [sp, #0x10]\n"
        "stp x20, x19, [sp, #0x20]\n"
        DIAG_LOAD_GLOBAL("x16", g_diag_page_c904000)
        "mov x20, x16\n"
        DIAG_JUMP(g_diag_resume_loader_reload_update)
    );
}

extern "C" __attribute__((naked, noinline)) void hook_diag_userinfo_set_sp() {
    asm volatile(
        DIAG_SAVE_ARGS()
        "bl diag_log_userinfo_set_sp\n"
        DIAG_RESTORE_ARGS()
        "stp x30, x21, [sp, #-0x20]!\n"
        "stp x20, x19, [sp, #0x10]\n"
        DIAG_LOAD_GLOBAL("x16", g_diag_page_c90a000)
        "mov x21, x16\n"
        "mov w19, w1\n"
        DIAG_JUMP(g_diag_resume_userinfo_set_sp)
    );
}

extern "C" __attribute__((naked, noinline)) void hook_diag_tour_set_sp() {
    asm volatile(
        DIAG_SAVE_ARGS()
        "bl diag_log_tour_set_sp\n"
        DIAG_RESTORE_ARGS()
        "stp x30, x21, [sp, #-0x20]!\n"
        "stp x20, x19, [sp, #0x10]\n"
        DIAG_LOAD_GLOBAL("x16", g_diag_page_c90a000)
        "mov x21, x16\n"
        "mov w19, w1\n"
        DIAG_JUMP(g_diag_resume_tour_set_sp)
    );
}

// --- diagnostic logger helpers (normal C++, called from the trampolines)

struct DiagCounter {
    uint32_t n = 0;
    uint32_t logged = 0;
};

bool diag_should_log(DiagCounter& c, uint32_t first, uint32_t every,
                     uint32_t max_logs = 240) {
    c.n++;
    if (c.logged >= max_logs) return false;
    if (c.logged < first) { c.logged++; return true; }
    if (every && (c.n % every) == 0) { c.logged++; return true; }
    return false;
}

void diag_cs_string(void* s, char* out, size_t cap) {
    if (!out || cap == 0) return;
    if (!s) { snprintf(out, cap, "<null>"); return; }
    int len = uid_string_len(s);
    if (len <= 0 || len > 512) { snprintf(out, cap, "<len=%d>", len); return; }
    uid_to_ascii((const uint16_t*)((const char*)s + 0x14), len, out, cap);
}

void diag_action_desc(void* action, char* out, size_t cap) {
    if (!out || cap == 0) return;
    if (!action) { snprintf(out, cap, "<null>"); return; }
    char type[80];
    void* ts = *(void**)((char*)action + 0x18);
    diag_cs_string(ts, type, sizeof(type));
    int32_t uid = *(int32_t*)((char*)action + 0x38);
    snprintf(out, cap, "type=\"%s\" id=%d", type, uid);
}

DiagCounter g_dc_try_update, g_dc_update, g_dc_msg_recv, g_dc_process_action,
            g_dc_send_validated, g_dc_apply_action, g_dc_battle_fatal,
            g_dc_reconnect_ui, g_dc_init_socket, g_dc_enough_sp,
            g_dc_loader_reload, g_dc_loader_reload_update,
            g_dc_userinfo_set_sp, g_dc_tour_set_sp;

extern "C" bool diag_pre_try_update(void* self, void* a1, void* a2) {
    (void)a1; (void)a2;
    uint64_t now = mono_ms();
    bool skip = false;
    uint32_t skipped = 0;
    {
        std::lock_guard<std::mutex> lk(g_suppress_lock);
        if (g_suppress_self && now <= g_suppress_until_ms) {
            if (self == g_suppress_self) {
                skip = true;
                g_suppress_self = nullptr;
                g_suppress_until_ms = 0;
                skipped = ++g_suppress_skipped;
            }
        } else if (g_suppress_self) {
            g_suppress_self = nullptr;
            g_suppress_until_ms = 0;
        }
    }
    if (skip) {
        if (skipped <= 40 || (skipped % 20) == 0) {
            nlog("diag: [%llu] TryUpdateState self=%p SKIPPED local-spawn resync #%u",
                 (unsigned long long)now, self, skipped);
        }
        return true;
    }
    if (diag_should_log(g_dc_try_update, 80, 20)) {
        nlog("diag: [%llu] TryUpdateState self=%p n=%u",
             (unsigned long long)now, self, g_dc_try_update.n);
    }
    return false;
}

extern "C" void diag_log_update(void* self, void* a1, void* a2) {
    (void)a1; (void)a2;
    if (!diag_should_log(g_dc_update, 80, 20)) return;
    nlog("diag: [%llu] BattleStateUpdater.UpdateState self=%p n=%u",
         (unsigned long long)mono_ms(), self, g_dc_update.n);
}

bool cs_to_buf(void* s, char* out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = 0;
    if (!s) return false;
    int len = uid_string_len(s);
    if (len <= 0 || len > 8192) return false;
    int n = len < (int)(cap - 1) ? len : (int)(cap - 1);
    uid_to_ascii((const uint16_t*)((const char*)s + 0x14), n, out, cap);
    return out[0] != 0;
}

const char* find_last_str(const char* hay, const char* needle) {
    if (!hay || !needle || !*needle) return nullptr;
    const char* found = nullptr;
    const char* p = hay;
    size_t n = strlen(needle);
    while ((p = strstr(p, needle)) != nullptr) {
        found = p;
        p += n;
    }
    return found;
}

bool json_get_int_field_last(const char* json, const char* key, long* out) {
    if (!json || !key || !out) return false;
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char* p = find_last_str(json, needle);
    if (!p) return false;
    p += strlen(needle);
    const char* colon = strchr(p, ':');
    if (!colon) return false;
    p = colon + 1;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '-' && (*p < '0' || *p > '9')) return false;
    char* end = nullptr;
    long v = strtol(p, &end, 10);
    if (end == p) return false;
    *out = v;
    return true;
}

bool json_get_string_field_last(const char* json, const char* key,
                                char* out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = 0;
    if (!json || !key) return false;
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char* p = find_last_str(json, needle);
    if (!p) return false;
    p += strlen(needle);
    const char* colon = strchr(p, ':');
    if (!colon) return false;
    p = colon + 1;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return false;
    p++;
    size_t j = 0;
    while (*p && *p != '"' && *p != '\\' && j + 1 < cap) out[j++] = *p++;
    out[j] = 0;
    return j > 0;
}

bool get_local_uid_ascii(char* out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = 0;
    std::lock_guard<std::mutex> lk(g_uid_lock);
    if (g_local_uid_len <= 0 || g_local_uid_len > kMaxUidChars) return false;
    uid_to_ascii(g_local_uid, g_local_uid_len, out, cap);
    return out[0] != 0;
}

extern "C" void diag_log_msg_recv(void* ctrl, void* msg, void* a2) {
    (void)a2;
    uint64_t now = mono_ms();
    char json[4096];
    json[0] = 0;
    if (msg) cs_to_buf(*(void**)((char*)msg + 0x10), json, sizeof(json));

    long err = 0, uid = 0;
    bool has_err = false, has_uid = false;
    char sender[160];
    sender[0] = 0;
    bool spawn = false, local = false, rejected = false, armed = false;
    if (json[0]) {
        has_err = json_get_int_field_last(json, "ErrorCode", &err);
        has_uid = json_get_int_field_last(json, "UniqueId", &uid);
        json_get_string_field_last(json, "SenderId", sender, sizeof(sender));
        if (!sender[0]) {
            const char* ep = strstr(json, "\\\"ExecutorId\\\":\\\"");
            static const char epre[] = "\\\"ExecutorId\\\":\\\"";
            if (ep) {
                ep += sizeof(epre) - 1;
                size_t j = 0;
                while (*ep && *ep != '\\' && *ep != '"' && j + 1 < sizeof(sender))
                    sender[j++] = *ep++;
                sender[j] = 0;
            }
        }
        spawn = strstr(json, "SpawnUnitAction") != nullptr;
        char local_uid[160];
        local_uid[0] = 0;
        if (get_local_uid_ascii(local_uid, sizeof(local_uid)) && sender[0]) {
            local = strcmp(sender, local_uid) == 0;
        }
        bool empty_parts = strstr(json, "\\\"Participants\\\":[]") != nullptr;
        bool id_zero = strstr(json, "\\\"ID\\\":0") != nullptr;
        rejected = spawn && local &&
                   ((has_err && err != 0) || (empty_parts && id_zero));
        if (rejected && ctrl) {
            void* self = *(void**)((char*)ctrl + 0x70);
            if (self) {
                std::lock_guard<std::mutex> lk(g_suppress_lock);
                g_suppress_self = self;
                g_suppress_until_ms = now + 150;
                g_suppress_armed++;
                armed = true;
            }
        }
    }

    if (diag_should_log(g_dc_msg_recv, 160, 5)) {
        uint32_t armed_total = 0, skipped_total = 0;
        {
            std::lock_guard<std::mutex> lk(g_suppress_lock);
            armed_total = g_suppress_armed;
            skipped_total = g_suppress_skipped;
        }
        nlog("diag: [%llu] MessageReceived ctrl=%p msg=%p err=%ld(has=%d) uid=%ld "
             "sender=\"%s\" spawn=%d local=%d rejected=%d armed=%d(%u/%u) n=%u action=\"%.180s\"",
             (unsigned long long)now, ctrl, msg, err, has_err ? 1 : 0, uid,
             sender, spawn ? 1 : 0, local ? 1 : 0, rejected ? 1 : 0,
             armed ? 1 : 0, armed_total, skipped_total, g_dc_msg_recv.n, json);
    }
}

extern "C" void diag_log_process_action(void* ctrl, void* action, void* a2) {
    (void)a2;
    if (!diag_should_log(g_dc_process_action, 160, 25)) return;
    char desc[128];
    diag_action_desc(action, desc, sizeof(desc));
    nlog("diag: [%llu] ProcessAction ctrl=%p action=%p %s n=%u",
         (unsigned long long)mono_ms(), ctrl, action, desc, g_dc_process_action.n);
}

extern "C" void diag_log_send_validated(void* ctrl, void* action, void* a2) {
    (void)a2;
    if (!diag_should_log(g_dc_send_validated, 160, 25)) return;
    char desc[128];
    diag_action_desc(action, desc, sizeof(desc));
    nlog("diag: [%llu] SendValidatedAction ctrl=%p action=%p %s n=%u",
         (unsigned long long)mono_ms(), ctrl, action, desc, g_dc_send_validated.n);
}

extern "C" void diag_log_apply_action(void* ctrl, void* action, void* api) {
    if (!diag_should_log(g_dc_apply_action, 160, 5)) return;
    char desc[128];
    diag_action_desc(action, desc, sizeof(desc));
    char api_txt[96];
    diag_cs_string(api, api_txt, sizeof(api_txt));
    nlog("diag: [%llu] ApplyAction ctrl=%p action=%p api=\"%s\" %s n=%u",
         (unsigned long long)mono_ms(), ctrl, action, api_txt, desc,
         g_dc_apply_action.n);
}

extern "C" void diag_log_battle_fatal(void* self, void* reason, void* a2) {
    (void)a2;
    if (!diag_should_log(g_dc_battle_fatal, 60, 5)) return;
    char txt[128];
    diag_cs_string(reason, txt, sizeof(txt));
    nlog("diag: [%llu] BattleFatal self=%p reason=\"%s\" n=%u",
         (unsigned long long)mono_ms(), self, txt, g_dc_battle_fatal.n);
}

extern "C" void diag_log_reconnect_ui(void* self, void* a1, void* a2) {
    (void)a1; (void)a2;
    if (!diag_should_log(g_dc_reconnect_ui, 60, 5)) return;
    nlog("diag: [%llu] TryShowBattleReconnectUi self=%p n=%u",
         (unsigned long long)mono_ms(), self, g_dc_reconnect_ui.n);
}

extern "C" void diag_log_init_socket(void* self, void* resp, void* compat) {
    if (!diag_should_log(g_dc_init_socket, 80, 10)) return;
    nlog("diag: [%llu] InitBattleSocket ctrl=%p resp=%p compat=%p n=%u",
         (unsigned long long)mono_ms(), self, resp, compat, g_dc_init_socket.n);
}

extern "C" void diag_log_enough_sp(void* self, void* player_id, void* a2) {
    (void)a2;
    if (!diag_should_log(g_dc_enough_sp, 160, 5)) return;
    char pid[128];
    diag_cs_string(player_id, pid, sizeof(pid));
    nlog("diag: [%llu] IsEnoughSpawnPoints self=%p playerId=\"%s\" n=%u",
         (unsigned long long)mono_ms(), self, pid, g_dc_enough_sp.n);
}

extern "C" void diag_log_loader_reload(void* self, void* a1, void* a2) {
    (void)a1; (void)a2;
    if (!diag_should_log(g_dc_loader_reload, 80, 5)) return;
    nlog("diag: [%llu] Loader.Reload self=%p n=%u",
         (unsigned long long)mono_ms(), self, g_dc_loader_reload.n);
}

extern "C" void diag_log_loader_reload_update(void* self, void* a1, void* a2) {
    (void)a1; (void)a2;
    if (!diag_should_log(g_dc_loader_reload_update, 80, 5)) return;
    nlog("diag: [%llu] Loader.ReloadOnUpdate self=%p n=%u",
         (unsigned long long)mono_ms(), self, g_dc_loader_reload_update.n);
}

void diag_log_set_sp_common(const char* cls_name, void* self, int value,
                            int user_id_off, int bot_off, int prop_off,
                            DiagCounter& dc) {
    if (!diag_should_log(dc, 100, 25)) return;
    CoinSelfInfo ci;
    coin_check_self(self, user_id_off, bot_off, &ci);
    void* prop = self ? *(void**)((char*)self + prop_off) : nullptr;
    int32_t old = prop ? *(int32_t*)((char*)prop + 0x18) : -1;
    char self_txt[kMaxUidChars + 1];
    self_txt[0] = 0;
    if (ci.uid_str && ci.uid_len > 0) {
        uid_to_ascii((const uint16_t*)((const char*)ci.uid_str + 0x14),
                     ci.uid_len, self_txt, sizeof(self_txt));
    }
    nlog("diag: [%llu] %s.set_SpawnPoints self=%p value=%d old_prop=%d bot=%d "
         "self_uid=\"%s\" local=%d n=%u",
         (unsigned long long)mono_ms(), cls_name, self, value, old, ci.bot,
         self_txt, ci.local ? 1 : 0, dc.n);
}

extern "C" void diag_log_userinfo_set_sp(void* self, int value, void* a2) {
    (void)a2;
    diag_log_set_sp_common("UserInfo", self, value, 0x1B0, 0x218, 0x240,
                           g_dc_userinfo_set_sp);
}

extern "C" void diag_log_tour_set_sp(void* self, int value, void* a2) {
    (void)a2;
    diag_log_set_sp_common("TournamentUserInfo", self, value, 0x250, 0x2B8, 0x2E0,
                           g_dc_tour_set_sp);
}

bool patch_diag_entry(const char* tag, const char* ns, const char* cls,
                      const char* method, int argc, uintptr_t expect_rva,
                      const uint32_t expect[4], void* target, uintptr_t* resume_slot) {
    Il2CppClass* k = find_class(ns, cls);
    if (!k) { nlog("diag_hook: %s class %s.%s missing", tag, ns, cls); return false; }
    void* fn = follow_thunks(k, method, argc);
    if (!fn) { nlog("diag_hook: %s method %s/%d missing", tag, method, argc); return false; }
    uintptr_t rva = g_il2cpp_base ? (uintptr_t)fn - g_il2cpp_base : 0;
    uint32_t cur[4] = { 0, 0, 0, 0 };
    memcpy(cur, fn, sizeof(cur));
    nlog("diag_hook: %s fn=%p rva=0x%lx cur=%08x %08x %08x %08x expect_rva=0x%lx",
         tag, fn, (unsigned long)rva, cur[0], cur[1], cur[2], cur[3],
         (unsigned long)expect_rva);
    if (rva != expect_rva) {
        nlog("diag_hook: %s rva mismatch -> skip", tag);
        return false;
    }
    struct {
        uint32_t ldr_x16_pc8;
        uint32_t br_x16;
        uint64_t addr;
    } __attribute__((packed)) stub;
    stub.ldr_x16_pc8 = 0x58000050u;
    stub.br_x16 = 0xD61F0200u;
    stub.addr = (uint64_t)(uintptr_t)target;
    if (cur[0] == stub.ldr_x16_pc8 && cur[1] == stub.br_x16 &&
        memcmp(&cur[2], &stub.addr, sizeof(stub.addr)) == 0) {
        nlog("diag_hook: %s already installed -> %p", tag, target);
        return true;
    }
    for (int i = 0; i < 4; i++) {
        if (cur[i] != expect[i]) {
            nlog("diag_hook: %s insn[%d] mismatch cur=%08x expect=%08x -> skip",
                 tag, i, cur[i], expect[i]);
            return false;
        }
    }
    *resume_slot = (uintptr_t)fn + 16;
    char label[128];
    snprintf(label, sizeof(label), "diag_hook:%s", tag);
    bool ok = write_exec_bytes(fn, &stub, sizeof(stub), label);
    nlog("diag_hook: %s installed=%d target=%p resume=%p",
         tag, ok ? 1 : 0, target, (void*)*resume_slot);
    return ok;
}

bool g_diag_hooks_attempted = false;

void apply_diag_hooks() {
    if (g_diag_hooks_attempted) return;
    if (!api.ok) load_api();
    if (!api.ok || !g_il2cpp_base) {
        nlog("diag_hook: api/base not ready (api=%d base=%p)", api.ok ? 1 : 0,
             (void*)g_il2cpp_base);
        return;
    }
    g_diag_hooks_attempted = true;
    g_diag_page_c8fd000 = g_il2cpp_base + 0xC8FD000UL;
    g_diag_page_c904000 = g_il2cpp_base + 0xC904000UL;
    g_diag_page_c90a000 = g_il2cpp_base + 0xC90A000UL;
    int ok = 0, total = 0;

    {
        static const uint32_t w[4] = { 0xf81c0ffe, 0xa9015ff8, 0xa90257f6, 0xa9034ff4 };
        total++; ok += patch_diag_entry("TryUpdateState", "Meta.Implementation.BattleStateRequesting",
            "BattleStateUpdater", "TryUpdateState", 0, 0x5504C4CUL, w,
            (void*)&hook_diag_try_update_state, &g_diag_resume_try_update) ? 1 : 0;
    }
    {
        static const uint32_t w[4] = { 0xa9bd5ffe, 0xa90157f6, 0xa9024ff4, 0x90039f93 };
        total++; ok += patch_diag_entry("UpdateState", "Meta.Implementation.BattleStateRequesting",
            "BattleStateUpdater", "UpdateState", 0, 0x550D8D0UL, w,
            (void*)&hook_diag_update_state, &g_diag_resume_update) ? 1 : 0;
    }
    {
        static const uint32_t w[4] = { 0xd100c3ff, 0xa90157fe, 0xa9024ff4, 0x90039fd5 };
        total++; ok += patch_diag_entry("MessageReceived", "Meta.Implementation",
            "MergeGameController", "MessageReceived", 1, 0x5505A14UL, w,
            (void*)&hook_diag_message_received, &g_diag_resume_msg_recv) ? 1 : 0;
    }
    {
        static const uint32_t w[4] = { 0xf81c0ffe, 0xa9015ff8, 0xa90257f6, 0xa9034ff4 };
        total++; ok += patch_diag_entry("ProcessAction", "Meta.Implementation",
            "MergeGameController", "ProcessAction", 1, 0x5507360UL, w,
            (void*)&hook_diag_process_action, &g_diag_resume_process_action) ? 1 : 0;
    }
    {
        static const uint32_t w[4] = { 0xd10103ff, 0xa9015ffe, 0xa90257f6, 0xa9034ff4 };
        total++; ok += patch_diag_entry("SendValidatedAction", "Meta.Implementation",
            "MergeGameController", "SendValidatedAction", 1, 0x5507A1CUL, w,
            (void*)&hook_diag_send_validated, &g_diag_resume_send_validated) ? 1 : 0;
    }
    {
        static const uint32_t w[4] = { 0xd10143ff, 0xf90013fe, 0xa90357f6, 0xa9044ff4 };
        total++; ok += patch_diag_entry("ApplyAction", "Meta.Implementation",
            "MergeGameController", "ApplyAction", 2, 0x5505FB4UL, w,
            (void*)&hook_diag_apply_action, &g_diag_resume_apply_action) ? 1 : 0;
    }
    {
        static const uint32_t w[4] = { 0xa9bd5ffe, 0xa90157f6, 0xa9024ff4, 0xd0039fb6 };
        total++; ok += patch_diag_entry("BattleFatal", "Meta.Implementation",
            "MergeGameController", "BattleFatal", 1, 0x5507060UL, w,
            (void*)&hook_diag_battle_fatal, &g_diag_resume_battle_fatal) ? 1 : 0;
    }
    {
        static const uint32_t w[4] = { 0xa9be57fe, 0xa9014ff4, 0xf0039fb4, 0xaa0003f3 };
        total++; ok += patch_diag_entry("TryShowBattleReconnectUi", "Meta.Implementation",
            "MergeGameController", "TryShowBattleReconnectUi", 0, 0x5506F08UL, w,
            (void*)&hook_diag_reconnect_ui, &g_diag_resume_reconnect_ui) ? 1 : 0;
    }
    {
        static const uint32_t w[4] = { 0xd10203ff, 0xf90013fe, 0xa9036ffc, 0xa90467fa };
        total++; ok += patch_diag_entry("InitBattleSocket", "Meta.Implementation",
            "MergeGameController", "InitBattleSocket", 2, 0x5505388UL, w,
            (void*)&hook_diag_init_socket, &g_diag_resume_init_socket) ? 1 : 0;
    }
    {
        static const uint32_t w[4] = { 0xd101c3ff, 0xf90023fe, 0xa90557f6, 0xa9064ff4 };
        total++; ok += patch_diag_entry("IsEnoughSpawnPoints", "SharedLogic.Requests.MergeGame",
            "BattleField", "IsEnoughSpawnPoints", 1, 0x6A06198UL, w,
            (void*)&hook_diag_enough_sp, &g_diag_resume_enough_sp) ? 1 : 0;
    }
    {
        static const uint32_t w[4] = { 0xd10103ff, 0xa9015ffe, 0xa90257f6, 0xa9034ff4 };
        total++; ok += patch_diag_entry("Loader.Reload", "Core",
            "Loader", "Reload", 0, 0x612AF64UL, w,
            (void*)&hook_diag_loader_reload, &g_diag_resume_loader_reload) ? 1 : 0;
    }
    {
        static const uint32_t w[4] = { 0xf81d0ffe, 0xa90157f6, 0xa9024ff4, 0xb0033ed4 };
        total++; ok += patch_diag_entry("Loader.ReloadOnUpdate", "Core",
            "Loader", "ReloadOnUpdate", 0, 0x612B2E8UL, w,
            (void*)&hook_diag_loader_reload_update, &g_diag_resume_loader_reload_update) ? 1 : 0;
    }
    {
        static const uint32_t w[4] = { 0xa9be57fe, 0xa9014ff4, 0xb002ee15, 0x2a0103f3 };
        total++; ok += patch_diag_entry("UserInfo.set_SpawnPoints",
            "SharedLogic.MergeGame.Models.Implementation", "UserInfo",
            "set_SpawnPoints", 1, 0x6B49DE0UL, w,
            (void*)&hook_diag_userinfo_set_sp, &g_diag_resume_userinfo_set_sp) ? 1 : 0;
    }
    {
        static const uint32_t w[4] = { 0xa9be57fe, 0xa9014ff4, 0xf002ee35, 0x2a0103f3 };
        total++; ok += patch_diag_entry("TournamentUserInfo.set_SpawnPoints",
            "SharedLogic.MergeGame.Models.Implementation", "TournamentUserInfo",
            "set_SpawnPoints", 1, 0x6B434E4UL, w,
            (void*)&hook_diag_tour_set_sp, &g_diag_resume_tour_set_sp) ? 1 : 0;
    }
    nlog("diag_hook: applied=%d/%d", ok, total);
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

// Unlimited in-match spawn coins for the local player only. Hooks and
// identity logic are defined above; BaseUserInfo.get_SpawnPoints is untouched.
bool apply_unlimited_match_coins() {
    if (!api.ok) load_api();
    if (!api.ok) { nlog("match_coins: api not ready"); return false; }
    if (g_unlimited_match_coins) {
        refresh_local_user_id(false);
        return true;
    }
    bool user = patch_spawn_points_hook(
        "UserInfo", "UserInfo", 0x6B49D98UL,
        (void*)&hook_userinfo_spawn_points, 0x1B0, 0x218, 0x240);
    bool tour = patch_spawn_points_hook(
        "TournamentUserInfo", "TournamentUserInfo", 0x6B4349CUL,
        (void*)&hook_tournament_spawn_points, 0x250, 0x2B8, 0x2E0);
    g_unlimited_match_coins = user && tour;
    refresh_local_user_id(true);
    nlog("match_coins: user=%d tournament=%d applied=%d (local-player only, base untouched)",
         user ? 1 : 0, tour ? 1 : 0, g_unlimited_match_coins ? 1 : 0);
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
        snprintf(buf, sizeof(buf), "api=%d ctrl=%d gold=%d gems=%d floors=%d prot=0 coins=%d uid=%d",
                 api.ok ? 1 : 0, g_controller ? 1 : 0, gold, hard, floors,
                 g_unlimited_match_coins ? 1 : 0, has_local_uid() ? 1 : 0);
        nlog("diag: %s", buf);
    }
    return env->NewStringUTF(buf);
}

JNIEXPORT void JNICALL Java_com_modmenu_Native_nMaintain(JNIEnv*, jclass) {
    std::lock_guard<std::mutex> lk(g_lock);
    if (!g_diag_hooks_attempted) apply_diag_hooks();
    if (g_unlimited_match_coins) refresh_local_user_id(false);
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
    // Match coins only replaces two UserInfo getters with local-only hooks;
    // it does not depend on SharedController/Player being resolved yet.
    if (id == 3) {
        bool ok = apply_unlimited_match_coins();
        apply_diag_hooks();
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

#include <jni.h>
#include <android/log.h>
#include <dlfcn.h>
#include <link.h>
#include <unistd.h>
#include <fcntl.h>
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

// caches
void* g_controller = nullptr; // SharedController*
void* g_player = nullptr;     // Player*
void* g_resources = nullptr;  // DictionarySignalProp<ResourceType,int,int>*

// cheats applied
bool g_no_ads = false;
bool g_free_upgrades = false;
bool g_pass_unlocked = false;
bool g_no_card_cost = false;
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

void* resolve_game() {
    if (g_controller && g_player && g_resources) return g_controller;
    if (!ensure_attached()) nlog("resolve: attach failed");

    nlog("resolve: finding ProjectContext");
    Il2CppClass* pc = find_class("Zenject", "ProjectContext");
    if (!pc) { nlog("resolve: ProjectContext class missing"); return nullptr; }
    nlog("resolve: invoking ProjectContext.Instance");
    Il2CppObject* inst = invoke(find_method(pc, "get_Instance", 0), nullptr, nullptr, "ProjectContext.Instance");
    if (!inst) { nlog("resolve: ProjectContext.Instance null"); return nullptr; }
    nlog("resolve: ProjectContext.Instance=%p", (void*)inst);
    Il2CppObject* container = invoke(find_method(api.object_get_class(inst), "get_Container", 0), inst, nullptr, "ProjectContext.Container");
    if (!container) { nlog("resolve: Container null"); return nullptr; }
    nlog("resolve: container=%p", (void*)container);

    Il2CppClass* ctx_k = find_class("Core.Common.Providers.Presenters", "ClientContext");
    if (!ctx_k) { nlog("ClientContext class missing"); return nullptr; }
    Il2CppObject* ctx = nullptr;
    {
        Il2CppClass* dc = api.object_get_class(container);
        Il2CppMethodInfo* resolve = find_method(dc, "Resolve", 1, "System", "Type");
        if (!resolve) { nlog("DiContainer.Resolve(Type) missing"); return nullptr; }
        log_method_target("resolve: DiContainer.Resolve(Type)", resolve);
        Il2CppObject* type_obj = api.type_get_object(api.class_get_type(ctx_k));
        if (!type_obj) { nlog("type_get_object failed"); return nullptr; }
        void* params[1] = { (void*)type_obj };
        nlog("resolve: DiContainer.Resolve(ClientContext)");
        ctx = invoke(resolve, container, params, "DiContainer.Resolve(ClientContext)");
    }
    if (!ctx) { nlog("resolve: ClientContext null"); return nullptr; }
    nlog("resolve: ctx=%p", (void*)ctx);

    Il2CppClass* ctx_cls = api.object_get_class(ctx);
    nlog("resolve: get_Logic");
    Il2CppObject* logic = invoke(find_method(ctx_cls, "get_Logic", 0), ctx, nullptr, "ClientContext.Logic");
    if (!logic) { nlog("Logic null"); return nullptr; }
    g_controller = logic;

    nlog("resolve: get_State");
    Il2CppObject* state = invoke(find_method(api.object_get_class(logic), "get_State", 0), logic, nullptr, "SharedController.State");
    if (state) {
        nlog("resolve: get_Player");
        Il2CppObject* player = invoke(find_method(api.object_get_class(state), "get_Player", 0), state, nullptr, "ClientState.Player");
        if (player) {
            g_player = player;
            nlog("resolve: get_Resources");
            Il2CppObject* res = invoke(find_method(api.object_get_class(player), "get_Resources", 0), player, nullptr, "Player.Resources");
            if (res) g_resources = res;
        }
    }
    nlog("resolved controller=%p player=%p resources=%p", g_controller, g_player, g_resources);
    if (g_controller && g_player && g_resources) g_state = 2;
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

bool patch_method(Il2CppClass* k, const char* name, int argc, uint32_t w0, uint32_t w1) {
    if (!k) return false;
    Il2CppMethodInfo* m = find_method(k, name, argc);
    if (!m) { nlog("patch: %s/%d not found", name, argc); return false; }
    void* fn = *(void**)m; // methodPointer is the first field of MethodInfo
    if (!fn) { nlog("patch: %s/%d has no methodPointer", name, argc); return false; }
    uint32_t insns[2] = { w0, w1 };
    uintptr_t ps = (uintptr_t)sysconf(_SC_PAGESIZE);
    uintptr_t start = (uintptr_t)fn & ~(ps - 1);
    uintptr_t end = (((uintptr_t)fn + sizeof(insns)) + ps - 1) & ~(ps - 1);
    size_t len = (size_t)(end - start);

    if (mprotect((void*)start, len, PROT_READ | PROT_WRITE) != 0) {
        if (mprotect((void*)start, len, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
            nlog("patch: mprotect rw failed for %s/%d (errno)", name, argc);
            return false;
        }
    }
    memcpy(fn, insns, sizeof(insns));
    __builtin___clear_cache((char*)fn, (char*)fn + sizeof(insns));
    mprotect((void*)start, len, PROT_READ | PROT_EXEC);
    nlog("patch: %s/%d @ %p -> %08x %08x", name, argc, fn, w0, w1);
    return true;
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

void apply_no_ads() {
    if (g_no_ads) return;
    Il2CppClass* ads = find_class("Ads", "AdsController");
    if (!ads) { nlog("no_ads: AdsController missing"); return; }
    bool a = patch_bool(ads, "TryShowRewardedAd", 1, false);
    bool b = patch_bool(ads, "TryShowRewardedAd", 2, false);
    bool c = patch_bool(ads, "TryShowInterstitialAd", 1, false);
    bool d = patch_bool(ads, "TryShowInterstitialAd", 2, false);
    g_no_ads = a || c;
    nlog("no_ads applied rewarded=%d/%d interstitial=%d/%d", a, b, c, d);
}

void apply_free_upgrades() {
    if (g_free_upgrades) return;
    bool a = patch_int(find_class("UI.Views.UnitCards", "InfoCardButtonsViewModel"), "GetUpgradeCost", 0, 0);
    Il2CppClass* sel = find_class("UI.Views.UnitCards.FoundCardMenu", "SelectedFoundUnitCardMenuViewModel");
    bool b = patch_int(sel, "GetUpgradeCost", 0, 0);
    bool c = patch_bool(sel, "GetIfEnoughCoinsFroUpgrade", 0, true);
    Il2CppClass* jok = find_class("UI.Views.Joker", "PurchaseConfirmationJokerCardsViewModel");
    bool d = patch_int(jok, "get_GoldUpgradeCost", 0, 0);
    bool e = patch_bool(jok, "GetIfUpgradeCoinsEnough", 0, true);
    bool f = patch_bool(jok, "get_IsUnitOrJokerCardsInsufficient", 0, false);
    g_free_upgrades = b || d;
    nlog("free upgrades infoCard=%d selected=%d/%d joker=%d/%d/%d", a, b, c, d, e, f);
}

void apply_pass_unlock() {
    if (g_pass_unlocked) return;
    Il2CppClass* k = find_class("SharedLogic.Requests.Festivals", "FestivalPremiumAbstract");
    if (!k) { nlog("pass: FestivalPremiumAbstract missing"); return; }
    bool a = patch_bool(k, "HasBought", 0, true);
    bool b = patch_bool(k, "HasBought", 1, true);
    bool c = patch_bool(k, "HasPremium", 1, true);
    g_pass_unlocked = a || b || c;
    nlog("pass unlock HasBought0=%d HasBought1=%d HasPremium=%d", a, b, c);
}

void apply_no_card_cost() {
    if (g_no_card_cost) return;
    Il2CppClass* s1 = find_class("SharedLogic.Definitions", "MergeGameSettings");
    Il2CppClass* s2 = find_class("SharedLogic.Definitions.Views", "MergeGameSettings");
    bool a = patch_int(s1, "get_SpawnCost", 0, 0);
    bool b = patch_int(s1, "get_StartMergePoints", 0, 9999);
    bool c = patch_bool(s1, "get_DisableMergeTimer", 0, true);
    bool d = patch_int(s2, "get_SpawnCost", 0, 0);
    bool e = patch_int(s2, "get_StartMergePoints", 0, 9999);
    bool f = patch_bool(s2, "get_DisableMergeTimer", 0, true);
    Il2CppClass* pv = find_class("UI.Views.Battle.Preview", "BaseBattlePreviewViewModel");
    bool g = patch_int(pv, "GetSpawnCost", 0, 0);
    bool h = patch_bool(pv, "IfMergePointEnough", 0, true);
    bool i = patch_bool(pv, "GetCanAddUnit", 0, true);
    g_no_card_cost = a || d || g;
    nlog("no card cost spawnCost=%d/%d/%d mergePoints=%d/%d mergeTimer=%d/%d preview=%d/%d", a, d, g, b, e, c, f, h, i);
}

void apply_free_spend() {
    if (g_free_spend) return;
    Il2CppClass* h = find_class("SharedLogic.Actions.Functions.Resources", "PlayerResourcesHelper");
    if (!h) { nlog("free spend: PlayerResourcesHelper missing"); return; }
    bool a = patch_void_noop(h, "SubtractResources", 3);
    g_free_spend = a;
    nlog("free spend SubtractResources=%d", a);
}

// ------------------------------------------------------------------- JNI impl

bool ensure_ready() {
    nlog("ensure_ready: begin api=%d state=%d", api.ok ? 1 : 0, g_state);
    install_signal_handlers();
    if (!api.ok) load_api();
    nlog("ensure_ready: api_ok=%d", api.ok ? 1 : 0);
    if (!api.ok) return false;
    if (g_state < 1) g_state = 1;
    resolve_game();
    nlog("ensure_ready: done ctrl=%p res=%p state=%d", g_controller, g_resources, g_state);
    return g_controller != nullptr && g_resources != nullptr;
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
        int gold = ensure_ready() ? get_resource(1) : -1;
        int hard = ensure_ready() ? get_resource(2) : -1;
        snprintf(buf, sizeof(buf), "api=%d ctrl=%d gold=%d gems=%d",
                 api.ok ? 1 : 0, g_controller ? 1 : 0, gold, hard);
        nlog("diag: %s", buf);
    }
    return env->NewStringUTF(buf);
}

JNIEXPORT jint JNICALL Java_com_modmenu_Native_nAddResource(JNIEnv*, jclass, jint type, jint amount) {
    std::lock_guard<std::mutex> lk(g_lock);
    if (!ensure_ready()) { nlog("add_resource: not ready"); return -1; }
    int before = get_resource(type);
    if (before < 0) before = 0;
    int target = before + amount;
    nlog("add_resource: type=%d amount=%d before=%d target=%d", type, amount, before, target);

    bool direct = set_resource(type, target);
    int after = get_resource(type);
    nlog("add_resource: type=%d amount=%d before=%d direct=%d after=%d", type, amount, before, direct ? 1 : 0, after);
    if (after >= target) return after;

    // Fallback: run the game's own AddResourcesAmountAction through SharedController.
    Il2CppClass* ak = find_class("SharedLogic.Actions.Cheats", "AddResourcesAmountAction");
    Il2CppClass* sc = find_class("SharedLogic.Processing", "SharedController");
    if (ak && sc) {
        Il2CppObject* action = api.object_new(ak);
        if (action) {
            int t = type, amt = amount;
            void* cargs[2] = { &t, &amt };
            bool ctor_ok = false;
            invoke(find_method(ak, ".ctor", 2), action, cargs, "AddResourcesAmountAction.ctor", &ctor_ok);
            if (ctor_ok) {
                void* pargs[2] = { (void*)action, nullptr };
                bool proc_ok = false;
                Il2CppObject* res = invoke(find_method(sc, "ProcessAction", 2), g_controller, pargs, "SharedController.ProcessAction", &proc_ok);
                bool ok = proc_ok && res && unbox_bool(res);
                after = get_resource(type);
                nlog("add_resource action: ProcessAction ok=%d now=%d", ok ? 1 : 0, after);
            }
        }
    }
    return after > before ? after : -4;
}

JNIEXPORT jint JNICALL Java_com_modmenu_Native_nSetCheat(JNIEnv*, jclass, jint id, jboolean on) {
    std::lock_guard<std::mutex> lk(g_lock);
    if (!on) return 1;
    if (!ensure_ready()) { nlog("cheat %d: not ready", id); return -1; }
    switch (id) {
        case 0: apply_no_ads(); return g_no_ads ? 1 : 0;
        case 1: apply_free_upgrades(); return g_free_upgrades ? 1 : 0;
        case 2: apply_pass_unlock(); return g_pass_unlocked ? 1 : 0;
        case 3: apply_no_card_cost(); return g_no_card_cost ? 1 : 0;
        case 4: apply_free_spend(); return g_free_spend ? 1 : 0;
        default: return -2;
    }
}

} // extern "C"

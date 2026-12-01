// vlua.cpp - SIGPROF-based Lua VM C function sampler
//
// 用途：在外网精确归因某个 Lua VM C 函数（如 luaH_getshortstr）
// 的 CPU 消耗到具体的 Lua 源码行。
//
// 原理：
//   1. 启动时通过 dlsym/dladdr1 拿到目标 C 函数的地址与符号大小，
//      得到 PC 范围 [addr, addr+size)。
//   2. setitimer(ITIMER_PROF) 周期触发 SIGPROF。
//   3. Signal handler 里：
//        - 读被中断的 PC（uc_mcontext）
//        - 若 PC 落在目标函数范围内，从 L->ci 拿到 (Proto*, pc_offset)
//        - 写到无锁 ring buffer（固定大小 int 数组，只做原子 +1）
//      Handler 中不调用任何 Lua API，不分配内存。
//   4. stop 时再把 (Proto*, pc_offset) 解析为 source:line，聚合输出报告。
//
// 指针稳定性假设：采样期间 Proto 对象不被 GC 回收——函数未 hot-reload 即成立。

#include <string>
#include <vector>
#include <unordered_map>
#include <map>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cstdarg>
#include <ctime>
#include <sys/time.h>
#include <signal.h>
#include <unistd.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <errno.h>
#include <link.h>
#include <ucontext.h>
#include <elf.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <pthread.h>
#include <setjmp.h>
#include <execinfo.h>

extern "C" {
#include "lua.h"
#include "lualib.h"
#include "lauxlib.h"
#include "lobject.h"
#include "lstate.h"
#include "lstring.h"
#include "lopcodes.h"
}

// ----------------------------------------------------------------------------
// 日志（与 pLua 风格一致）
// ----------------------------------------------------------------------------

static const int open_debug = 0;

static void vlog(const char *header, const char *file, const char *func, int pos,
                 const char *fmt, ...) {
    FILE *pLog = fopen("vlua.log", "a+");
    if (pLog == NULL) {
        return;
    }

    time_t clock1 = time(0);
    struct tm *tptr = localtime(&clock1);
    struct timeval tv;
    gettimeofday(&tv, NULL);

    fprintf(pLog, "===========================[%d.%d.%d, %d.%d.%d %llu]%s:%d,%s:===========================\n%s",
            tptr->tm_year + 1900, tptr->tm_mon + 1, tptr->tm_mday,
            tptr->tm_hour, tptr->tm_min, tptr->tm_sec,
            (long long) ((tv.tv_sec) * 1000 + (tv.tv_usec) / 1000),
            file, pos, func, header);

    va_list ap;
    va_start(ap, fmt);
    vfprintf(pLog, fmt, ap);
    fprintf(pLog, "\n\n");
    va_end(ap);
    fclose(pLog);
}

#define VLOG(...)  if (open_debug) { vlog("[DEBUG] ", __FILE__, __FUNCTION__, __LINE__, __VA_ARGS__); }
#define VERR(...)              { vlog("[ERROR] ", __FILE__, __FUNCTION__, __LINE__, __VA_ARGS__); }

// ----------------------------------------------------------------------------
// 采样配置
// ----------------------------------------------------------------------------

// Ring buffer 容量（条数）。100Hz 下可连续采样约 2.7 分钟不回绕。
// 单条 Sample 约 16 KB（depth + 64 frames × 260 字节），1<<14 ≈ 256 MB
// 虚拟内存预留；命中率较低时可采更长时间，回绕后老样本被覆盖、报告会
// 给出 WARN: ring buffer overflowed 提示。
static const size_t RING_BUFFER_SIZE = 1 << 14;

// Sample 内嵌的 source 字符串最大长度（截断）
static const size_t SAMPLE_SRC_MAX = 127;

// 每个采样最大栈深度（同 pLua 的 MAX_STACK_SIZE）
static const int MAX_STACK_DEPTH = 64;

// ----------------------------------------------------------------------------
// 采样数据结构
// ----------------------------------------------------------------------------

// 一帧栈信息（自包含，不持有 Lua 堆指针）
// name: 函数名，优先从上一帧的调用指令推导（类似 ar->name），
//       拿不到则用 "function <source:linedefined>" 格式
// line: 当前执行行号（savedpc 解析），用于文本报告的 top hotspots
struct StackFrame {
    char name[SAMPLE_SRC_MAX + 1];   // 函数/帧显示名
    char source[SAMPLE_SRC_MAX + 1]; // proto->source
    int  line;                       // 当前执行行号
};

// 一次完整的采样：完整 Lua 调用栈（从栈底到栈顶）
struct Sample {
    int depth;                            // 有效帧数
    StackFrame frames[MAX_STACK_DEPTH];   // frames[0] = 栈底，frames[depth-1] = 栈顶
};

// ----------------------------------------------------------------------------
// 工具：从 ELF 拿到符号地址和大小
// ----------------------------------------------------------------------------

// 通过 dlsym 查符号（只能找到 DYNAMIC 段里的导出符号）
static int resolve_symbol_dlsym(const char *name, uintptr_t *out_addr, size_t *out_size) {
    void *addr = dlsym(RTLD_DEFAULT, name);
    if (!addr) {
        return -1;
    }

    Dl_info info;
    ElfW(Sym) *sym = NULL;
    if (dladdr1(addr, &info, (void**)&sym, RTLD_DL_SYMENT) == 0 || !sym) {
        return -1;
    }

    *out_addr = (uintptr_t) addr;
    *out_size = (size_t) sym->st_size;
    return 0;
}

// 从 ELF 静态 symtab 里找 symbol
// 这是为了应对：像 hive 这种把 Lua 静态链接进来的可执行文件，
// luaH_getshortstr 等内部函数往往是 'static'/'local' 符号，
// 不在 .dynsym 中，dlsym 找不到，但存在于 .symtab 中（除非 strip）。
//
// 实现思路：打开文件（由 dl_iterate_phdr 的回调给出路径和加载基址）、
// mmap 只读、扫 section header 找 .symtab 和 .strtab，遍历符号表。
struct SymtabSearchCtx {
    const char *name;
    uintptr_t   found_addr;
    size_t      found_size;
    int         found;
};

static int search_symtab_in_file(const char *path, uintptr_t load_base,
                                 SymtabSearchCtx *ctx) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return -1;
    }

    void *map = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) {
        return -1;
    }

    const uint8_t *base = (const uint8_t *) map;
    const ElfW(Ehdr) *eh = (const ElfW(Ehdr) *) base;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0) {
        munmap(map, st.st_size);
        return -1;
    }

    const ElfW(Shdr) *sh = (const ElfW(Shdr) *) (base + eh->e_shoff);
    const ElfW(Shdr) *symtab = NULL;
    const ElfW(Shdr) *strtab = NULL;

    for (int i = 0; i < eh->e_shnum; i++) {
        if (sh[i].sh_type == SHT_SYMTAB) {
            symtab = &sh[i];
            if (sh[i].sh_link < eh->e_shnum) {
                strtab = &sh[sh[i].sh_link];
            }
            break;
        }
    }

    int ok = -1;
    if (symtab && strtab) {
        const ElfW(Sym) *syms = (const ElfW(Sym) *) (base + symtab->sh_offset);
        const char *strs = (const char *) (base + strtab->sh_offset);
        size_t n = symtab->sh_size / symtab->sh_entsize;

        for (size_t i = 0; i < n; i++) {
            const ElfW(Sym) *s = &syms[i];
            if (ELF64_ST_TYPE(s->st_info) != STT_FUNC) {
                continue;
            }
            if (s->st_size == 0) {
                continue;
            }
            const char *sn = strs + s->st_name;
            if (strcmp(sn, ctx->name) == 0) {
                // 对于可执行文件（ET_EXEC），st_value 是绝对地址，load_base 通常 0
                // 对于 PIE/共享库（ET_DYN），需要加上 load_base
                uintptr_t addr = (uintptr_t) s->st_value;
                if (eh->e_type == ET_DYN) {
                    addr += load_base;
                }
                ctx->found_addr = addr;
                ctx->found_size = s->st_size;
                ctx->found = 1;
                ok = 0;
                break;
            }
        }
    }

    munmap(map, st.st_size);
    return ok;
}

static int dl_iter_cb(struct dl_phdr_info *info, size_t sz, void *data) {
    (void) sz;
    SymtabSearchCtx *ctx = (SymtabSearchCtx *) data;
    if (ctx->found) {
        return 1;
    }

    const char *path = info->dlpi_name;
    // 主程序 dlpi_name 通常为 ""，需要替换成 /proc/self/exe
    char buf[1024];
    if (!path || !*path) {
        ssize_t r = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (r > 0) {
            buf[r] = 0;
            path = buf;
        }
        else return 0;
    }

    search_symtab_in_file(path, (uintptr_t) info->dlpi_addr, ctx);
    return ctx->found ? 1 : 0;
}

static int resolve_symbol_symtab(const char *name, uintptr_t *out_addr, size_t *out_size) {
    SymtabSearchCtx ctx;
    ctx.name = name;
    ctx.found = 0;
    ctx.found_addr = 0;
    ctx.found_size = 0;
    dl_iterate_phdr(dl_iter_cb, &ctx);
    if (!ctx.found) {
        return -1;
    }
    *out_addr = ctx.found_addr;
    *out_size = ctx.found_size;
    return 0;
}

// 优先 dlsym（快），失败再扫 ELF symtab（能找到 static 符号）
static int resolve_symbol(const char *name, uintptr_t *out_addr, size_t *out_size) {
    if (resolve_symbol_dlsym(name, out_addr, out_size) == 0 && *out_size > 0) {
        return 0;
    }
    if (resolve_symbol_symtab(name, out_addr, out_size) == 0 && *out_size > 0) {
        return 0;
    }
    VERR("resolve_symbol(%s) failed (not in .dynsym nor .symtab). "
         "Make sure the binary is not stripped.", name);
    return -1;
}

// ----------------------------------------------------------------------------
// Signal handler —— 必须保持最小，只做异步信号安全的操作
// ----------------------------------------------------------------------------

// Thread-local jmp_buf：用于在 SIGPROF handler 读可疑指针时，如果触发
// SIGSEGV/SIGBUS 能回跳放弃本次采样。
// 使用 __thread 而不是 thread_local，避免依赖 C++11 运行时初始化（signal 安全）
static __thread sigjmp_buf  tl_segv_jmp;
static __thread volatile int tl_segv_armed = 0;
static __thread volatile int tl_segv_hit   = 0;

// SIGSEGV/SIGBUS handler：只在 vlua handler 执行期间（tl_segv_armed=1）接管
// 其他时候保持原语义（chain 到应用自己的 handler 或内核默认行为）
static struct sigaction g_prev_sigsegv;
static struct sigaction g_prev_sigbus;
// SIGPROF 原 handler：start 时保存，stop 时恢复，避免污染宿主进程的
// SIGPROF 处理（比如宿主自己也用 ITIMER_PROF 做 profiling）
static struct sigaction g_prev_sigprof;

static void segv_handler(int sig, siginfo_t *si, void *ucontext) {
    if (tl_segv_armed) {
        tl_segv_hit = 1;
        siglongjmp(tl_segv_jmp, 1);
        // never return
    }
    // 不是 vlua 触发的 SEGV，转发给原 handler
    struct sigaction *prev = (sig == SIGBUS) ? &g_prev_sigbus : &g_prev_sigsegv;
    if (prev->sa_flags & SA_SIGINFO) {
        if (prev->sa_sigaction) {
            prev->sa_sigaction(sig, si, ucontext);
        }
    } else {
        if (prev->sa_handler == SIG_DFL) {
            // 恢复默认行为并重新触发（让进程该崩就崩）
            signal(sig, SIG_DFL);
            raise(sig);
        } else if (prev->sa_handler == SIG_IGN) {
            // ignore
        } else if (prev->sa_handler) {
            prev->sa_handler(sig);
        }
    }
}

// 跨平台读 PC：x86_64 用 REG_RIP，aarch64 用 pc
static inline uintptr_t get_pc_from_ucontext(const ucontext_t *uc) {
#if defined(__x86_64__)
    return (uintptr_t) uc->uc_mcontext.gregs[REG_RIP];
#elif defined(__i386__)
    return (uintptr_t) uc->uc_mcontext.gregs[REG_EIP];
#elif defined(__aarch64__)
    return (uintptr_t) uc->uc_mcontext.pc;
#else
    return 0;
#endif
}

// 判断 ci 是否是一个 Lua 函数帧（复制自 lstate.h 的 isLua 宏）
static inline int ci_is_lua(const CallInfo *ci) {
    return ci->callstatus & CIST_LUA;
}

// 检查 TValue 是否是 Lua closure（不用 check_exp 以避免 assert）
// LUA_TLCL | BIT_ISCOLLECTABLE = 0x46
static inline int tvalue_is_lclosure(const TValue *o) {
    return (o->tt_ & 0x7F) == (LUA_TLCL | (1 << 6)); // ctb(LUA_TLCL)
}

// 校验指针对齐，防御 signal 打断瞬间读到半更新状态
static inline int ptr_aligned(const void *p, size_t align) {
    return ((uintptr_t) p & (align - 1)) == 0;
}

// 在 signal handler 里做"尽力防御"：如果 L 正在栈扩容、ci 链表正在被
// 修改，我们可能读到脏数据。但只要通过了这些 sanity check，访问
// 就不会 segfault（最多数据不准确，对统计热点无影响）。
//
// 极端情况（如热更 + GC 把 Proto 内存回收给 OS）下仍可能 SIGSEGV，
// 这种情况由 SEGV trampoline (sigsetjmp/siglongjmp) 兜底，放弃本次采样。
//
// 这里的关键前提：signal 打断时，CPU 正在执行目标 C 函数（如
// luaH_getshortstr），说明当前线程正在 VM 调度中，L->ci 指向的 Lua
// 帧对应的 closure/proto 在绝大多数情况下是 rooted 的——它就在 Lua 栈上。
// 数据拷贝完成后就不再持有指针，后续报告阶段绝对安全。
// 从 Proto 的 locvars 查找局部变量名（复制自 lfunc.c luaF_getlocalname 的逻辑）
// local_number 从 1 开始（register + 1）
static inline const char *get_localname(const Proto *p, int local_number, int pc) {
    if (!p->locvars) {
        return NULL;
    }
    for (int i = 0; i < p->sizelocvars && p->locvars[i].startpc <= pc; i++) {
        if (pc < p->locvars[i].endpc) {
            local_number--;
            if (local_number == 0) {
                TString *ts = p->locvars[i].varname;
                if (ts && ptr_aligned(ts, 8)) {
                    return (const char *) ts + sizeof(UTString);
                }
                return NULL;
            }
        }
    }
    return NULL;
}

// 尝试从 caller 的 CALL 指令推导被调用函数的名字。
// 原理同 Lua 5.3 ldebug.c 的 funcnamefromcode + getobjname，
// 只做常见 fast path：
//   1. GETTABUP/GETTABLE/SELF 后跟 CALL → 从常量表拿 key 名
//   2. GETUPVAL 后跟 CALL → 从 upvalues 描述符拿 upvalue 名
//   3. MOVE 后跟 CALL → 从 locvars 拿局部变量名
// 返回函数名字符串指针（指向 Proto 内部数据），失败返回 NULL。
static inline const char *try_get_funcname_from_caller(
    const Proto *caller_p, int caller_pc)
{
    if (!caller_p || !caller_p->code) {
        return NULL;
    }
    if (caller_pc < 0 || caller_pc >= caller_p->sizecode) {
        return NULL;
    }

    Instruction call_inst = caller_p->code[caller_pc];
    OpCode call_op = GET_OPCODE(call_inst);
    if (call_op != OP_CALL && call_op != OP_TAILCALL) {
        return NULL;
    }

    int call_a = GETARG_A(call_inst);

    // 看 CALL 前一条指令
    if (caller_pc < 1) {
        return NULL;
    }
    Instruction prev_inst = caller_p->code[caller_pc - 1];
    OpCode prev_op = GET_OPCODE(prev_inst);
    int prev_a = GETARG_A(prev_inst);

    // 前一条指令的目标寄存器必须是 CALL 的函数寄存器
    if (prev_a != call_a) {
        return NULL;
    }

    switch (prev_op) {
        case OP_GETTABUP:   // R(A) = UpValue[B][RK(C)]
        case OP_GETTABLE:   // R(A) = R(B)[RK(C)]
        case OP_SELF: {     // R(A+1) = R(B); R(A) = R(B)[RK(C)]
            int key_idx = GETARG_C(prev_inst);
            if (!ISK(key_idx)) {
                return NULL;
            }
            int k_idx = INDEXK(key_idx);
            if (k_idx < 0 || k_idx >= caller_p->sizek) {
                return NULL;
            }
            const TValue *kv = &caller_p->k[k_idx];
            if ((kv->tt_ & 0x3F) != LUA_TSHRSTR) {
                return NULL;
            }
            const TString *ts = (const TString *) kv->value_.gc;
            if (!ts || !ptr_aligned(ts, 8)) {
                return NULL;
            }
            return (const char *) ts + sizeof(UTString);
        }

        case OP_GETUPVAL: {  // R(A) = UpValue[B]
            int uv_idx = GETARG_B(prev_inst);
            if (uv_idx < 0 || uv_idx >= caller_p->sizeupvalues) {
                return NULL;
            }
            if (!caller_p->upvalues) {
                return NULL;
            }
            TString *ts = caller_p->upvalues[uv_idx].name;
            if (!ts || !ptr_aligned(ts, 8)) {
                return NULL;
            }
            return (const char *) ts + sizeof(UTString);
        }

        case OP_MOVE: {  // R(A) = R(B)
            int reg_b = GETARG_B(prev_inst);
            return get_localname(caller_p, reg_b + 1, caller_pc - 1);
        }

        default:
            return NULL;
    }
}

// 从一个 CallInfo 提取帧信息到 StackFrame。
// 返回 1 成功，0 失败（跳过该帧）。
//
// caller_p / caller_pc 用于推导函数名（看 caller 的 CALL 指令前一条指令
// 来找函数名常量）。如果推导失败，fallback 到 "function <source:linedefined>"。
static inline int extract_frame(const CallInfo *ci, const lua_State *L,
                                const Proto *caller_p, int caller_pc,
                                StackFrame *out) {
    StkId func = ci->func;
    if (!func || !ptr_aligned(func, 8)) {
        return 0;
    }
    if (L->stack && L->stack_last) {
        if (func < L->stack || func > L->stack_last) {
            return 0;
        }
    }
    if (!tvalue_is_lclosure(func)) {
        return 0;
    }

    const GCObject *gc = func->value_.gc;
    if (!gc || !ptr_aligned(gc, 8)) {
        return 0;
    }

    const LClosure *cl = (const LClosure *) gc;
    const Proto *p = cl->p;
    if (!p || !ptr_aligned(p, 8)) {
        return 0;
    }

    // 解析当前执行行号
    int line = -1;
    const Instruction *code = p->code;
    int sizecode = p->sizecode;
    int *lineinfo = p->lineinfo;
    int sizelineinfo = p->sizelineinfo;
    int pc_offset = -1;
    if (code && sizecode > 0 && lineinfo && sizelineinfo > 0) {
        const Instruction *savedpc = ci->u.l.savedpc;
        if (savedpc) {
            ptrdiff_t d = savedpc - code - 1;
            if (d >= 0 && d < sizecode && d < sizelineinfo) {
                pc_offset = (int) d;
                line = lineinfo[pc_offset];
            }
        }
    }
    out->line = line;

    // 拷贝 source 字符串
    char src_buf[SAMPLE_SRC_MAX + 1];
    src_buf[0] = 0;
    TString *src_ts = p->source;
    if (src_ts && ptr_aligned(src_ts, 8)) {
        const char *src = (const char *) src_ts + sizeof(UTString);
        for (size_t i = 0; i < SAMPLE_SRC_MAX; i++) {
            char c = src[i];
            src_buf[i] = c;
            if (c == 0) {
                break;
            }
        }
        src_buf[SAMPLE_SRC_MAX] = 0;
    }
    memcpy(out->source, src_buf, sizeof(src_buf));

    // 生成函数名：优先从 caller 推导真实函数名
    const char *fname = try_get_funcname_from_caller(caller_p, caller_pc);
    if (fname) {
        snprintf(out->name, SAMPLE_SRC_MAX, "'%s'", fname);
    } else {
        int linedefined = p->linedefined;
        if (linedefined == 0) {
            snprintf(out->name, SAMPLE_SRC_MAX, "main chunk");
        } else {
            snprintf(out->name, SAMPLE_SRC_MAX, "function <%s:%d>", src_buf, linedefined);
        }
    }
    out->name[SAMPLE_SRC_MAX] = 0;

    return 1;
}

// ----------------------------------------------------------------------------
// Per-lua_State sessions + process-wide SIGPROF
//
// The SIGPROF handler is process-wide (ITIMER_PROF) and must stay async-signal
// safe: no Lua APIs, no allocation, no locks, no std:: containers. Sessions are
// published to a fixed slot table while SIGPROF is blocked. Stopping one
// session must not stop others.
//
// Sessions are not safe to start/stop or sample from multiple OS threads at
// once; all API calls and VM execution for a profiled state must stay on the
// same thread (same limitation as pLua).
// ----------------------------------------------------------------------------

static const uint32_t PLUA_PRO_MAGIC = 0x41554C50; // 'PLUA' LE
static const uint32_t PLUA_PRO_VERSION_V2 = 2;
static const uint32_t PLUA_PRO_KIND_CPU = 1;
static const uint32_t PLUA_PRO_BACKEND_SIGPROF = 1;
// vLua does not use a VM instruction hook for sampling; the v2 header still
// requires a non-zero hook-step field for pLua-compatible tools.
static const uint32_t PLUA_PRO_HOOK_STEP = 1;

static const int DEFAULT_CPU_INTERVAL_MS = 10;
static const int MAX_SESSIONS = 64;

static const int BACKTRACE_MAX_DEPTH = 64;

struct ProfilerSession {
    // Signal-handler fields (plain C types only).
    lua_State *volatile L;
    volatile sig_atomic_t running;
    uintptr_t target_addr;
    uintptr_t target_end;
    Sample *samples;
    volatile uint64_t write_idx;
    volatile uint64_t hit_count;
    volatile uint64_t total_tick;

    // Main-thread only. The handler never touches these.
    int interval_ms;
    std::string target_name;
    std::string filename;
    std::string text_report;
    std::string last_error;
    std::string pending_func;
    std::string pending_file;
};

static std::map<lua_State *, ProfilerSession *> g_sessions;
static ProfilerSession *volatile g_active[MAX_SESSIONS];

static int g_timer_users = 0;
static int g_timer_interval_ms = 0;
static int g_handlers_installed = 0;

static int g_default_interval_ms = DEFAULT_CPU_INTERVAL_MS;
static int g_defaults_loaded = 0;

static std::string g_last_error;

static const char *kSessionAnchorKey = "vlua.session_anchor";

struct SessionAnchor {
    lua_State *owner;
};

static void destroy_session(ProfilerSession *s);
static void ensure_session_anchor(lua_State *L);
static int start_impl(lua_State *L, const char *func_name, const char *file, int interval_ms);
static int stop_impl(lua_State *L);

static void set_error(ProfilerSession *s, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_last_error = buf;
    if (s) {
        s->last_error = buf;
    }
    VERR("%s", buf);
}

static void load_env_defaults() {
    if (g_defaults_loaded) {
        return;
    }
    g_defaults_loaded = 1;
    const char *v = getenv("VLUA_CPU_INTERVAL_MS");
    if (v && *v) {
        char *end = NULL;
        long n = strtol(v, &end, 10);
        if (end != v && n > 0 && n < 1000000) {
            g_default_interval_ms = (int) n;
        }
    }
}

static ProfilerSession *get_session(lua_State *L, int create) {
    auto it = g_sessions.find(L);
    if (it != g_sessions.end()) {
        return it->second;
    }
    if (!create) {
        return NULL;
    }
    load_env_defaults();
    ProfilerSession *s = new ProfilerSession();
    s->L = L;
    s->running = 0;
    s->target_addr = 0;
    s->target_end = 0;
    s->samples = NULL;
    s->write_idx = 0;
    s->hit_count = 0;
    s->total_tick = 0;
    s->interval_ms = g_default_interval_ms;
    g_sessions[L] = s;
    ensure_session_anchor(L);
    return s;
}

static int session_anchor_gc(lua_State *L) {
    SessionAnchor *a = (SessionAnchor *) lua_touserdata(L, 1);
    if (!a || !a->owner) {
        return 0;
    }
    lua_State *owner = a->owner;
    a->owner = NULL;
    auto it = g_sessions.find(owner);
    if (it == g_sessions.end()) {
        return 0;
    }
    destroy_session(it->second);
    return 0;
}

static void ensure_session_anchor(lua_State *L) {
    lua_getfield(L, LUA_REGISTRYINDEX, kSessionAnchorKey);
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, LUA_REGISTRYINDEX, kSessionAnchorKey);
    }
    lua_pushlightuserdata(L, L);
    lua_newtable(L);
    SessionAnchor *a = (SessionAnchor *) lua_newuserdata(L, sizeof(SessionAnchor));
    a->owner = L;
    if (luaL_newmetatable(L, "vlua.session_anchor_mt")) {
        lua_pushcfunction(L, session_anchor_gc);
        lua_setfield(L, -2, "__gc");
    }
    lua_setmetatable(L, -2);
    lua_setfield(L, -2, "anchor");
    lua_pushthread(L);
    lua_setfield(L, -2, "thread");
    lua_rawset(L, -3);
    lua_pop(L, 1);
}

static void detach_session_anchor(lua_State *L) {
    lua_getfield(L, LUA_REGISTRYINDEX, kSessionAnchorKey);
    if (lua_istable(L, -1)) {
        lua_pushlightuserdata(L, L);
        lua_rawget(L, -2);
        if (lua_istable(L, -1)) {
            lua_getfield(L, -1, "anchor");
            SessionAnchor *a = (SessionAnchor *) lua_touserdata(L, -1);
            if (a) {
                a->owner = NULL;
            }
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        lua_pushlightuserdata(L, L);
        lua_pushnil(L);
        lua_rawset(L, -3);
    }
    lua_pop(L, 1);
}

static void block_sigprof(sigset_t *old) {
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGPROF);
    pthread_sigmask(SIG_BLOCK, &block, old);
}

static void restore_sigmask(const sigset_t *old) {
    pthread_sigmask(SIG_SETMASK, old, NULL);
}

static int publish_session(ProfilerSession *s) {
    sigset_t old;
    block_sigprof(&old);
    int slot = -1;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (g_active[i] == s) {
            slot = i;
            break;
        }
        if (slot < 0 && g_active[i] == NULL) {
            slot = i;
        }
    }
    int ok = 0;
    if (slot >= 0) {
        g_active[slot] = s;
        ok = 1;
    }
    restore_sigmask(&old);
    return ok;
}

static void unpublish_session(ProfilerSession *s) {
    sigset_t old;
    block_sigprof(&old);
    s->running = 0;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (g_active[i] == s) {
            g_active[i] = NULL;
        }
    }
    restore_sigmask(&old);
}

static int check_lua_version(lua_State *L, ProfilerSession *s) {
    const lua_Number *ver = lua_version(L);
    if (!ver) {
        set_error(s, "vLua could not read lua_version(); expected Lua 5.3.x "
                     "(vendored 5.3.6 private VM layout). Lua 5.4 is not supported.");
        return -1;
    }
    int v = (int) *ver;
    if (v != 503) {
        set_error(s, "vLua requires Lua 5.3.x (vendored 5.3.6 private VM layout); "
                     "this lua_State reports version %d. Lua 5.4 is not supported.", v);
        return -1;
    }
    if (!ptr_aligned(L, 8) || !L->l_G || !ptr_aligned(L->l_G, 8)) {
        set_error(s, "lua_State VM layout does not match Lua 5.3.6 private structs "
                     "(l_G missing or unaligned). The host process must use a matching 5.3.x VM.");
        return -1;
    }
    return 0;
}

static inline int session_pc_hit(const ProfilerSession *s, uintptr_t pc,
                                 int have_bt, void **bt, int nbt) {
    if (pc >= s->target_addr && pc < s->target_end) {
        return 1;
    }
    if (!have_bt) {
        return 0;
    }
    for (int i = 0; i < nbt; i++) {
        uintptr_t addr = (uintptr_t) bt[i];
        if (addr >= s->target_addr && addr < s->target_end) {
            return 1;
        }
    }
    return 0;
}

static void sample_session(ProfilerSession *s) {
    lua_State *L = s->L;
    if (!L) {
        return;
    }

    if (sigsetjmp(tl_segv_jmp, 1) != 0) {
        tl_segv_armed = 0;
        return;
    }
    tl_segv_armed = 1;

    if (!ptr_aligned(L, 8)) {
        tl_segv_armed = 0;
        return;
    }

    const CallInfo *lua_cis[MAX_STACK_DEPTH];
    int num_lua_cis = 0;

    CallInfo *ci = L->ci;
    while (ci && num_lua_cis < MAX_STACK_DEPTH) {
        if (!ptr_aligned(ci, 8)) {
            break;
        }
        if (ci_is_lua(ci)) {
            lua_cis[num_lua_cis++] = ci;
        }
        ci = ci->previous;
    }

    StackFrame tmp_frames[MAX_STACK_DEPTH];
    int tmp_depth = 0;

    for (int i = 0; i < num_lua_cis; i++) {
        const Proto *caller_p = NULL;
        int caller_pc = -1;

        if (i + 1 < num_lua_cis) {
            const CallInfo *caller_ci = lua_cis[i + 1];
            StkId caller_func = caller_ci->func;
            if (caller_func && ptr_aligned(caller_func, 8) &&
                tvalue_is_lclosure(caller_func)) {
                const GCObject *caller_gc = caller_func->value_.gc;
                if (caller_gc && ptr_aligned(caller_gc, 8)) {
                    const LClosure *caller_cl = (const LClosure *) caller_gc;
                    caller_p = caller_cl->p;
                    if (caller_p && ptr_aligned(caller_p, 8) && caller_p->code) {
                        const Instruction *caller_savedpc = caller_ci->u.l.savedpc;
                        if (caller_savedpc) {
                            ptrdiff_t d = caller_savedpc - caller_p->code - 1;
                            if (d >= 0 && d < caller_p->sizecode) {
                                caller_pc = (int) d;
                            }
                        }
                    } else {
                        caller_p = NULL;
                    }
                }
            }
        }

        if (extract_frame(lua_cis[i], L, caller_p, caller_pc,
                          &tmp_frames[tmp_depth])) {
            tmp_depth++;
        }
    }

    tl_segv_armed = 0;

    if (tmp_depth == 0 || !s->samples) {
        return;
    }

    uint64_t idx = s->write_idx++;
    Sample *slot = &s->samples[idx & (RING_BUFFER_SIZE - 1)];
    slot->depth = tmp_depth;
    for (int i = 0; i < tmp_depth; i++) {
        slot->frames[i] = tmp_frames[tmp_depth - 1 - i];
    }
    s->hit_count++;
}

static unsigned peek_nccalls(ProfilerSession *s) {
    lua_State *L = s->L;
    if (!L) {
        return 0;
    }
    if (sigsetjmp(tl_segv_jmp, 1) != 0) {
        tl_segv_armed = 0;
        return 0;
    }
    tl_segv_armed = 1;
    unsigned n = 0;
    if (ptr_aligned(L, 8)) {
        n = (unsigned) L->nCcalls;
    }
    tl_segv_armed = 0;
    return n;
}

static void signal_handler(int sig, siginfo_t *si, void *ucontext) {
    (void) sig;
    (void) si;

    ucontext_t *uc = (ucontext_t *) ucontext;
    uintptr_t pc = get_pc_from_ucontext(uc);

    ProfilerSession *hits[MAX_SESSIONS];
    unsigned ncc[MAX_SESSIONS];
    int nhit = 0;
    int need_bt = 0;

    for (int i = 0; i < MAX_SESSIONS; i++) {
        ProfilerSession *s = g_active[i];
        if (!s || !s->running) {
            continue;
        }
        s->total_tick++;
        if (pc < s->target_addr || pc >= s->target_end) {
            need_bt = 1;
        }
    }

    void *frames[BACKTRACE_MAX_DEPTH];
    int nframes = 0;
    if (need_bt) {
        nframes = backtrace(frames, BACKTRACE_MAX_DEPTH);
    }

    unsigned max_ncc = 0;
    int any_hit = 0;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        ProfilerSession *s = g_active[i];
        if (!s || !s->running) {
            continue;
        }
        if (!session_pc_hit(s, pc, need_bt, frames, nframes)) {
            continue;
        }
        unsigned n = peek_nccalls(s);
        hits[nhit] = s;
        ncc[nhit] = n;
        nhit++;
        any_hit = 1;
        if (n > max_ncc) {
            max_ncc = n;
        }
    }
    if (!any_hit) {
        return;
    }

    // One running session: sample it (backward compatible, including C-API
    // calls where nCcalls may be 0). Several sessions: prefer the lua_State
    // that is actually inside the VM (highest nCcalls).
    for (int i = 0; i < nhit; i++) {
        if (nhit > 1 && ncc[i] < max_ncc) {
            continue;
        }
        sample_session(hits[i]);
    }
}

static int install_handlers() {
    if (g_handlers_installed) {
        return 0;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = signal_handler;
    sa.sa_flags = SA_RESTART | SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGPROF, &sa, &g_prev_sigprof) != 0) {
        set_error(NULL, "sigaction(SIGPROF) failed: %s", strerror(errno));
        return -1;
    }

    struct sigaction sa_segv;
    memset(&sa_segv, 0, sizeof(sa_segv));
    sa_segv.sa_sigaction = segv_handler;
    sa_segv.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa_segv.sa_mask);
    if (sigaction(SIGSEGV, &sa_segv, &g_prev_sigsegv) != 0) {
        set_error(NULL, "sigaction(SIGSEGV) failed: %s", strerror(errno));
        sigaction(SIGPROF, &g_prev_sigprof, NULL);
        return -1;
    }
    if (sigaction(SIGBUS, &sa_segv, &g_prev_sigbus) != 0) {
        set_error(NULL, "sigaction(SIGBUS) failed: %s", strerror(errno));
        sigaction(SIGSEGV, &g_prev_sigsegv, NULL);
        sigaction(SIGPROF, &g_prev_sigprof, NULL);
        return -1;
    }
    g_handlers_installed = 1;
    return 0;
}

static void uninstall_handlers() {
    if (!g_handlers_installed) {
        return;
    }
    sigaction(SIGSEGV, &g_prev_sigsegv, NULL);
    sigaction(SIGBUS, &g_prev_sigbus, NULL);
    sigaction(SIGPROF, &g_prev_sigprof, NULL);
    g_handlers_installed = 0;
}

static int start_timer(int interval_ms) {
    if (g_timer_users > 0) {
        if (g_timer_interval_ms != interval_ms) {
            return -1;
        }
        g_timer_users++;
        return 0;
    }
    struct itimerval timer;
    timer.it_interval.tv_sec = interval_ms / 1000;
    timer.it_interval.tv_usec = (interval_ms % 1000) * 1000;
    timer.it_value = timer.it_interval;
    if (setitimer(ITIMER_PROF, &timer, NULL) != 0) {
        set_error(NULL, "setitimer failed: %s", strerror(errno));
        return -2;
    }
    g_timer_interval_ms = interval_ms;
    g_timer_users = 1;
    return 0;
}

static void stop_timer() {
    if (g_timer_users <= 0) {
        return;
    }
    g_timer_users--;
    if (g_timer_users == 0) {
        struct itimerval timer;
        memset(&timer, 0, sizeof(timer));
        setitimer(ITIMER_PROF, &timer, NULL);
        g_timer_interval_ms = 0;
        uninstall_handlers();
    }
}

// ----------------------------------------------------------------------------
// Report aggregation and .pro output (CPU v2 header + legacy body)
// ----------------------------------------------------------------------------

static const int PLUA_MAX_FUNC_NAME_SIZE = 127;
static const int PLUA_MAX_STACK_SIZE = 64;
static const int VALID_MIN_ID = 9;

struct CallStack {
    int depth;
    int stack[PLUA_MAX_STACK_SIZE];
};

struct CallStackHash {
    size_t operator()(const CallStack &cs) const {
        size_t hash = 0;
        for (int i = 0; i < cs.depth; i++) {
            int id = cs.stack[i];
            hash = (hash << 8) | (hash >> (8 * (sizeof(hash) - 1)));
            hash += (id * 31) + (id * 7) + (id * 3);
        }
        return hash;
    }
};

struct CallStackEqual {
    bool operator()(const CallStack &cs1, const CallStack &cs2) const {
        if (cs1.depth != cs2.depth) {
            return false;
        }
        return memcmp(cs1.stack, cs2.stack, sizeof(int) * cs1.depth) == 0;
    }
};

static int flush_file(int fd, const char *buf, size_t len) {
    while (len > 0) {
        ssize_t r = write(fd, buf, len);
        if (r <= 0) {
            return 0;
        }
        buf += r;
        len -= r;
    }
    return 1;
}

static std::string sanitize_source(const std::string &in) {
    std::string s = in;
    for (char &c : s) {
        if (c == '\n' || c == '\r' || c == '\t') {
            c = ' ';
        }
    }
    if (s.size() > 80) {
        s = s.substr(0, 77) + "...";
    }
    return s;
}

static std::string frame_name(const StackFrame &f) {
    return sanitize_source(f.name);
}

static std::string frame_line_name(const StackFrame &f) {
    char buf[256];
    std::string src = sanitize_source(f.source);
    if (f.line > 0) {
        snprintf(buf, sizeof(buf), "%s:%d", src.c_str(), f.line);
    } else {
        snprintf(buf, sizeof(buf), "%s:<unknown>", src.c_str());
    }
    return buf;
}

// Write a pLua-compatible .pro file with CPU v2 metadata:
//   header 24 bytes: magic, version=2, kind=CPU, backend=SIGPROF,
//                    interval_ms, hook_step
//   then the legacy body (call stacks + string table + count).
// Legacy (no-magic) readers that walk from the tail still work.
static int flush_pro_file(ProfilerSession *s, uint64_t to_scan) {
    int fd = open(s->filename.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0666);
    if (fd < 0) {
        set_error(s, "open %s failed: %s", s->filename.c_str(), strerror(errno));
        return -1;
    }

    uint32_t header[] = {
        PLUA_PRO_MAGIC,
        PLUA_PRO_VERSION_V2,
        PLUA_PRO_KIND_CPU,
        PLUA_PRO_BACKEND_SIGPROF,
        (uint32_t) s->interval_ms,
        PLUA_PRO_HOOK_STEP,
    };
    if (!flush_file(fd, (const char *) header, sizeof(header))) {
        set_error(s, "write header to %s failed", s->filename.c_str());
        close(fd);
        return -1;
    }

    std::unordered_map<std::string, int> str2id;
    int next_id = VALID_MIN_ID;
    std::unordered_map<CallStack, int, CallStackHash, CallStackEqual> cs_agg;

    for (uint64_t i = 0; i < to_scan; i++) {
        const Sample &samp = s->samples[i];
        if (samp.depth <= 0) {
            continue;
        }

        CallStack cs;
        memset(&cs, 0, sizeof(cs));
        cs.depth = samp.depth;

        for (int j = 0; j < samp.depth; j++) {
            std::string name = frame_name(samp.frames[j]);
            auto it = str2id.find(name);
            if (it == str2id.end()) {
                str2id[name] = next_id;
                cs.stack[j] = next_id;
                next_id++;
            } else {
                cs.stack[j] = it->second;
            }
        }
        cs_agg[cs]++;
    }

    for (auto &kv : cs_agg) {
        const CallStack &cs = kv.first;
        int count = kv.second;
        flush_file(fd, (const char *) &count, sizeof(count));
        flush_file(fd, (const char *) &cs, sizeof(cs));
    }

    int total_len = 0;
    for (auto &kv : str2id) {
        const std::string &str = kv.first;
        int id = kv.second;
        int len = (int) str.length();
        if (len > PLUA_MAX_FUNC_NAME_SIZE) {
            len = PLUA_MAX_FUNC_NAME_SIZE;
        }
        flush_file(fd, str.c_str(), len);
        flush_file(fd, (const char *) &len, sizeof(len));
        flush_file(fd, (const char *) &id, sizeof(id));
        total_len++;
    }
    flush_file(fd, (const char *) &total_len, sizeof(total_len));
    close(fd);
    return 0;
}

static std::string build_text_report(ProfilerSession *s,
    uint64_t total_hit, uint64_t total_tick, uint64_t written, uint64_t to_scan)
{
    struct LineCount { std::string name; uint64_t count; };
    std::unordered_map<std::string, uint64_t> top_agg;

    for (uint64_t i = 0; i < to_scan; i++) {
        const Sample &samp = s->samples[i];
        if (samp.depth <= 0) {
            continue;
        }
        std::string name = frame_line_name(samp.frames[samp.depth - 1]);
        top_agg[name]++;
    }

    std::vector<LineCount> sorted;
    sorted.reserve(top_agg.size());
    for (auto &kv : top_agg) {
        sorted.push_back({kv.first, kv.second});
    }
    std::sort(sorted.begin(), sorted.end(),
              [](const LineCount &a, const LineCount &b){ return a.count > b.count; });

    uint64_t analysable = 0;
    for (auto &kv : top_agg) {
        analysable += kv.second;
    }

    char buf[1024];
    std::string report;

    report += "====================  vLua sampling report  ====================\n";
    snprintf(buf, sizeof(buf), "target function   : %s\n", s->target_name.c_str());
    report += buf;
    snprintf(buf, sizeof(buf), "target addr range : [%p, %p)  size=%zu\n",
            (void *) s->target_addr, (void *) s->target_end,
            (size_t) (s->target_end - s->target_addr));
    report += buf;
    snprintf(buf, sizeof(buf), "output file       : %s\n", s->filename.c_str());
    report += buf;
    snprintf(buf, sizeof(buf), "sample interval   : %d ms\n", s->interval_ms);
    report += buf;
    snprintf(buf, sizeof(buf), "ring buffer size  : %zu\n", (size_t) RING_BUFFER_SIZE);
    report += buf;
    report += "\n";
    snprintf(buf, sizeof(buf), "total SIGPROF ticks        : %llu\n", (unsigned long long) total_tick);
    report += buf;
    snprintf(buf, sizeof(buf), "hits in target function    : %llu  (%.2f%% of ticks)\n",
            (unsigned long long) total_hit,
            total_tick > 0 ? 100.0 * total_hit / total_tick : 0.0);
    report += buf;
    snprintf(buf, sizeof(buf), "samples written to buffer  : %llu\n",
            (unsigned long long) (written < RING_BUFFER_SIZE ? written : RING_BUFFER_SIZE));
    report += buf;
    if (written > RING_BUFFER_SIZE) {
        snprintf(buf, sizeof(buf), "  * WARN: ring buffer overflowed, %llu samples discarded\n",
                (unsigned long long) (written - RING_BUFFER_SIZE));
        report += buf;
    }
    snprintf(buf, sizeof(buf), "samples analysable         : %llu\n", (unsigned long long) analysable);
    report += buf;
    report += "\n";

    report += "----------------------------------------------------------------\n";
    report += "Top hotspots (source:line -> count, pct of analysable)\n";
    report += "----------------------------------------------------------------\n";
    snprintf(buf, sizeof(buf), "%8s  %8s  %s\n", "count", "pct", "location");
    report += buf;
    size_t top_n = sorted.size() < 100 ? sorted.size() : 100;
    for (size_t i = 0; i < top_n; i++) {
        double pct = analysable > 0 ? 100.0 * sorted[i].count / analysable : 0.0;
        snprintf(buf, sizeof(buf), "%8llu  %7.2f%%  %s\n",
                (unsigned long long) sorted[i].count, pct, sorted[i].name.c_str());
        report += buf;
    }
    report += "\n";
    report += "================================================================\n";
    report += "(use tools/vlua -proto / -pprof / -flame on the .pro file for full callstacks)\n";

    return report;
}

static int start_impl(lua_State *L, const char *func_name, const char *file, int interval_ms) {
    load_env_defaults();
    ProfilerSession *s = get_session(L, 1);

    if (check_lua_version(L, s) != 0) {
        return -1;
    }
    if (s->running) {
        set_error(s, "vlua is already running on this lua_State; call stop() first");
        return -1;
    }
    if (!func_name || !*func_name) {
        set_error(s, "missing target C function name");
        return -1;
    }
    if (!file || !*file) {
        set_error(s, "missing output .pro path");
        return -1;
    }

    int interval = interval_ms > 0 ? interval_ms : g_default_interval_ms;
    if (interval <= 0) {
        interval = DEFAULT_CPU_INTERVAL_MS;
    }
    if (g_timer_users > 0 && g_timer_interval_ms != interval) {
        set_error(s, "SIGPROF interval is already %d ms (set by another lua_State); "
                     "requested %d ms. Stop other sessions or use the same interval.",
                  g_timer_interval_ms, interval);
        return -1;
    }

    {
        void *warmup_frames[1];
        (void) backtrace(warmup_frames, 1);
    }

    uintptr_t addr = 0;
    size_t size = 0;
    if (resolve_symbol(func_name, &addr, &size) != 0) {
        set_error(s, "target C function '%s' not found (not in .dynsym or .symtab). "
                     "The host binary may be stripped; verify with: nm <binary> | grep %s",
                  func_name, func_name);
        return -1;
    }

    if (!s->samples) {
        s->samples = (Sample *) calloc(RING_BUFFER_SIZE, sizeof(Sample));
        if (!s->samples) {
            set_error(s, "alloc ring buffer failed");
            return -1;
        }
    } else {
        memset(s->samples, 0, sizeof(Sample) * RING_BUFFER_SIZE);
    }
    s->write_idx = 0;
    s->hit_count = 0;
    s->total_tick = 0;
    s->target_name = func_name;
    s->target_addr = addr;
    s->target_end = addr + size;
    s->filename = file;
    s->interval_ms = interval;
    s->text_report.clear();

    if (install_handlers() != 0) {
        if (g_last_error.size()) {
            s->last_error = g_last_error;
        }
        return -1;
    }

    int timer_rc = start_timer(interval);
    if (timer_rc != 0) {
        if (timer_rc == -1) {
            set_error(s, "SIGPROF interval is already %d ms (set by another lua_State); "
                         "requested %d ms. Stop other sessions or use the same interval.",
                      g_timer_interval_ms, interval);
        } else if (s->last_error.empty() && !g_last_error.empty()) {
            s->last_error = g_last_error;
        }
        if (g_timer_users == 0) {
            uninstall_handlers();
        }
        return -1;
    }

    s->running = 1;
    if (!publish_session(s)) {
        s->running = 0;
        stop_timer();
        set_error(s, "too many concurrent vLua sessions (max %d)", MAX_SESSIONS);
        return -1;
    }

    printf("vlua started: target=%s addr=%p size=%zu file=%s interval=%dms\n",
           func_name, (void *) addr, size, file, interval);
    return 0;
}

static int stop_impl(lua_State *L) {
    ProfilerSession *s = get_session(L, 0);
    if (!s || !s->running) {
        set_error(s, "vlua is not running on this lua_State");
        return -1;
    }

    // Drop this session first so other sessions keep receiving SIGPROF.
    unpublish_session(s);
    stop_timer();

    uint64_t total_hit = s->hit_count;
    uint64_t total_tick = s->total_tick;
    uint64_t written = s->write_idx;
    uint64_t to_scan = written < RING_BUFFER_SIZE ? written : RING_BUFFER_SIZE;

    int wr = flush_pro_file(s, to_scan);
    s->text_report = build_text_report(s, total_hit, total_tick, written, to_scan);

    printf("vlua stopped: %llu ticks, %llu hits (%.2f%%), report -> %s\n",
           (unsigned long long) total_tick,
           (unsigned long long) total_hit,
           total_tick > 0 ? 100.0 * total_hit / total_tick : 0.0,
           s->filename.c_str());

    if (wr != 0) {
        return -1;
    }
    return 0;
}

static void destroy_session(ProfilerSession *s) {
    if (!s) {
        return;
    }
    lua_State *L = (lua_State *) s->L;
    if (s->running) {
        unpublish_session(s);
        stop_timer();
    } else {
        unpublish_session(s);
    }
    if (s->samples) {
        free(s->samples);
        s->samples = NULL;
    }
    if (L) {
        auto it = g_sessions.find(L);
        if (it != g_sessions.end() && it->second == s) {
            g_sessions.erase(it);
        }
        detach_session_anchor(L);
    }
    delete s;
}

// ----------------------------------------------------------------------------
// Lua binding + hookso injection entry points
// ----------------------------------------------------------------------------

static void StartHandlerHook(lua_State *L, lua_Debug *par) {
    (void) par;
    lua_sethook(L, NULL, 0, 0);
    ProfilerSession *s = get_session(L, 0);
    const char *func = (s && !s->pending_func.empty()) ? s->pending_func.c_str() : "";
    const char *file = (s && !s->pending_file.empty()) ? s->pending_file.c_str() : "";
    start_impl(L, func, file, 0);
}

static void StopHandlerHook(lua_State *L, lua_Debug *par) {
    (void) par;
    lua_sethook(L, NULL, 0, 0);
    stop_impl(L);
}

// hookso injection: lrealstart(L, "luaH_getshortstr", "./call.pro")
// Defers start_impl into a Lua VM-safe hook. Signature is unchanged.
extern "C" int lrealstart(lua_State *L, const char *func_name, const char *file) {
    ProfilerSession *s = get_session(L, 1);
    if (s->running) {
        set_error(s, "vlua is already running on this lua_State; call stop() first");
        return -1;
    }
    s->pending_func = func_name ? func_name : "";
    s->pending_file = file ? file : "";
    lua_sethook(L, StartHandlerHook, LUA_MASKCOUNT, 1);
    VLOG("lrealstart %s %s", func_name, file);
    return 0;
}

// hookso injection: lrealstop(L)
// Defers stop_impl into a Lua VM-safe hook. Do not clear running here.
extern "C" int lrealstop(lua_State *L) {
    lua_sethook(L, StopHandlerHook, LUA_MASKCOUNT, 1);
    VLOG("lrealstop");
    return 0;
}

// vlua.start(func_name, output_file [, interval_ms]) -> 0 | nil, err
static int l_start(lua_State *L) {
    const char *func_name = luaL_checkstring(L, 1);
    const char *file = luaL_checkstring(L, 2);
    int interval = 0;
    if (lua_gettop(L) >= 3 && !lua_isnil(L, 3)) {
        interval = (int) luaL_checkinteger(L, 3);
        if (interval <= 0) {
            lua_pushnil(L);
            lua_pushstring(L, "interval_ms must be a positive integer");
            return 2;
        }
    }
    int ret = start_impl(L, func_name, file, interval);
    if (ret == 0) {
        lua_pushinteger(L, 0);
        return 1;
    }
    lua_pushnil(L);
    lua_pushstring(L, g_last_error.empty() ? "vlua start failed" : g_last_error.c_str());
    return 2;
}

// vlua.stop() -> report | nil, err
static int l_stop(lua_State *L) {
    int ret = stop_impl(L);
    ProfilerSession *s = get_session(L, 0);
    if (ret == 0 && s) {
        lua_pushstring(L, s->text_report.c_str());
        return 1;
    }
    lua_pushnil(L);
    lua_pushstring(L, g_last_error.empty() ? "vlua is not running on this lua_State"
                                           : g_last_error.c_str());
    return 2;
}

static int l_status(lua_State *L) {
    ProfilerSession *s = get_session(L, 0);
    lua_newtable(L);

    lua_pushboolean(L, s && s->running);
    lua_setfield(L, -2, "running");

    if (s && !s->target_name.empty()) {
        lua_pushstring(L, s->target_name.c_str());
    } else {
        lua_pushnil(L);
    }
    lua_setfield(L, -2, "target");

    if (s && !s->filename.empty()) {
        lua_pushstring(L, s->filename.c_str());
    } else {
        lua_pushnil(L);
    }
    lua_setfield(L, -2, "output");

    lua_pushinteger(L, s ? s->interval_ms : g_default_interval_ms);
    lua_setfield(L, -2, "interval_ms");

    lua_pushinteger(L, s ? (lua_Integer) s->write_idx : 0);
    lua_setfield(L, -2, "samples");

    lua_pushinteger(L, s ? (lua_Integer) s->total_tick : 0);
    lua_setfield(L, -2, "ticks");

    lua_pushinteger(L, s ? (lua_Integer) s->hit_count : 0);
    lua_setfield(L, -2, "hits");

    lua_pushstring(L, "sigprof");
    lua_setfield(L, -2, "backend");

    lua_newtable(L);
    load_env_defaults();
    lua_pushinteger(L, g_default_interval_ms);
    lua_setfield(L, -2, "cpu_interval_ms");
    lua_setfield(L, -2, "config");
    return 1;
}

static int l_close(lua_State *L) {
    ProfilerSession *s = get_session(L, 0);
    if (!s) {
        lua_pushinteger(L, 0);
        return 1;
    }
    if (s->running) {
        stop_impl(L);
        s = get_session(L, 0);
    }
    if (s) {
        destroy_session(s);
    }
    lua_pushinteger(L, 0);
    return 1;
}

static int l_set_config(lua_State *L) {
    load_env_defaults();
    if (lua_istable(L, 1)) {
        lua_getfield(L, 1, "cpu_interval_ms");
        if (lua_isnumber(L, -1)) {
            int v = (int) lua_tointeger(L, -1);
            if (v > 0) {
                g_default_interval_ms = v;
            }
        }
        lua_pop(L, 1);
    }
    lua_pushinteger(L, 0);
    return 1;
}

static int l_get_config(lua_State *L) {
    load_env_defaults();
    lua_newtable(L);
    lua_pushinteger(L, g_default_interval_ms);
    lua_setfield(L, -2, "cpu_interval_ms");
    return 1;
}

extern "C" int luaopen_libvlua(lua_State *L) {
    luaL_checkversion(L);
    luaL_Reg l[] = {
        {"start",      l_start},
        {"stop",       l_stop},
        {"status",     l_status},
        {"close",      l_close},
        {"set_config", l_set_config},
        {"get_config", l_get_config},
        {NULL, NULL},
    };
    luaL_newlib(L, l);
    return 1;
}

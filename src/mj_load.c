/*
 * mj_load.c - the platform half of the C99 emit path.
 *
 * LoadLibraryA/dlopen, symbol lookup, unload, path join and mkdir -p.
 * Windows and POSIX differences stay here; mj_emit_c99.c stays portable.
 */
#include "mj_platform.h"
#include "mj_emit.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  include <windows.h>
#  include <direct.h>
#  include <fcntl.h>
#  include <io.h>
#  include <process.h>
#  include <sys/stat.h>
#else
#  include <dlfcn.h>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <unistd.h>
#  if defined(__APPLE__)
#    include <pthread.h>
#  endif
#endif

/* ---- C compiler for the C99 path ---- */

const char *mj_cc_default(void)
{
    const char *e = getenv("MJ_CC");
#ifdef _WIN32
    static char found[MAX_PATH];
    if (e && *e) return e;
    if (SearchPathA(NULL, "clang", ".exe", sizeof found, found, NULL))
        return found;
    return "gcc";
#else
    return (e && *e) ? e : "cc";
#endif
}

/* Portable default cache directory: MJ_CACHE_DIR wins, then the OS cache
 * location (LOCALAPPDATA on Windows, ~/Library/Caches on macOS,
 * $XDG_CACHE_HOME or ~/.cache on Linux/Unix), then TMPDIR/TEMP, and only
 * as a last resort a plain relative directory. Never a hardcoded
 * user-specific path. */
const char *mj_default_cache_dir(void)
{
    static char buf[1024];
    const char *e = getenv("MJ_CACHE_DIR");
    int n;
    if (e && *e) return e;
#if defined(_WIN32)
    e = getenv("LOCALAPPDATA");
    if (e && *e) {
        n = snprintf(buf, sizeof buf, "%s/mochijitty/cache", e);
        if (n > 0 && (size_t)n < sizeof buf) return buf;
    }
    e = getenv("TEMP");
    if (e && *e) {
        n = snprintf(buf, sizeof buf, "%s/mochijitty-cache", e);
        if (n > 0 && (size_t)n < sizeof buf) return buf;
    }
#elif defined(__APPLE__)
    e = getenv("HOME");
    if (e && *e) {
        n = snprintf(buf, sizeof buf, "%s/Library/Caches/mochijitty", e);
        if (n > 0 && (size_t)n < sizeof buf) return buf;
    }
    e = getenv("TMPDIR");
    if (e && *e) {
        n = snprintf(buf, sizeof buf, "%s/mochijitty-cache", e);
        if (n > 0 && (size_t)n < sizeof buf) return buf;
    }
#else
    e = getenv("XDG_CACHE_HOME");
    if (e && *e) {
        n = snprintf(buf, sizeof buf, "%s/mochijitty", e);
        if (n > 0 && (size_t)n < sizeof buf) return buf;
    }
    e = getenv("HOME");
    if (e && *e) {
        n = snprintf(buf, sizeof buf, "%s/.cache/mochijitty", e);
        if (n > 0 && (size_t)n < sizeof buf) return buf;
    }
    e = getenv("TMPDIR");
    if (e && *e) {
        n = snprintf(buf, sizeof buf, "%s/mochijitty-cache", e);
        if (n > 0 && (size_t)n < sizeof buf) return buf;
    }
#endif
    return ".mochijitty-cache";
}

/* ---- filesystem ---- */

static int mj_mkdir_one(const char *p)
{
#ifdef _WIN32
    return _mkdir(p);
#else
    return mkdir(p, 0777);
#endif
}

int mj_mkdir_p(const char *path)
{
    char tmp[1024];
    size_t n, i;

    if (!path || !*path) return -1;
    n = strlen(path);
    if (n >= sizeof tmp) return -1;
    memcpy(tmp, path, n + 1);

    for (i = 1; i < n; i++) {
        if (tmp[i] != '/' && tmp[i] != '\\') continue;
        if (tmp[i - 1] == ':') continue;          /* keep "C:" intact */
        tmp[i] = 0;
        if (mj_mkdir_one(tmp) != 0 && errno != EEXIST) return -1;
        tmp[i] = path[i];
    }
    if (mj_mkdir_one(tmp) != 0 && errno != EEXIST) return -1;
    return 0;
}

int mj_path_join(char *out, size_t out_sz, const char *dir, const char *name)
{
    size_t dl;
    int sep, n;

    if (!out || !out_sz || !name) return -1;
    if (!dir || !*dir) {
        if (strlen(name) >= out_sz) return -1;
        strcpy(out, name);
        return 0;
    }
    dl = strlen(dir);
    sep = (dir[dl - 1] != '/' && dir[dl - 1] != '\\');
    n = snprintf(out, out_sz, "%s%s%s", dir, sep ? "/" : "", name);
    return (n < 0 || (size_t)n >= out_sz) ? -1 : 0;
}

/* ---- running a tool with stderr captured to a log file ---- */

/*
 * Run argv[0] (searched in PATH) with stderr redirected to logpath.
 * argv[0] is resolved by the OS itself: on Windows SearchPathA + _spawnv,
 * because cmd.exe's own PATH search breaks on malformed PATH entries.
 * Returns 0 on success, nonzero on failure.
 */
int mj_spawn_capture(char *const argv[], const char *logpath)
{
#ifdef _WIN32
    char tool[MAX_PATH];
    const char *want = argv[0];

    /* An explicit path (MJ_CC=/path/to/clang) must be used as given.
     * SearchPathA treats a string containing a separator - and in practice
     * also one with spaces, like "C:/Program Files/LLVM/bin/clang.exe" - as
     * a bare filename, so it used to return a truncated/nonexistent path and
     * the engine tried to run "Files/LLVM/bin/clang.exe". */
    if (strchr(want, '/') || strchr(want, '\\')) {
        const char *dot = strrchr(want, '.');
        snprintf(tool, sizeof tool, "%s%s", want,
                 (dot && !strchr(dot, '/') && !strchr(dot, '\\')) ? "" : ".exe");
    } else if (SearchPathA(NULL, want, ".exe", sizeof tool, tool, NULL) == 0) {
        FILE *f = fopen(logpath, "wb");
        if (f) { fputs("C compiler not found in PATH\n", f); fclose(f); }
        return -1;
    }
    {
        /* Build a quoted command line and run it with CreateProcessA.
         * _spawnv does not quote argv[0], so a compiler path containing a
         * space was split into two arguments and the engine tried to run
         * "Files/LLVM/bin/clang.exe". Quoting here is what makes
         * MJ_CC="C:/Program Files/LLVM/bin/clang.exe" work. */
        char cmdline[4096];
        size_t p = 0;
        int i, n;
        HANDLE log = CreateFileA(logpath, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                                 CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        DWORD code = 1;

        if (log == INVALID_HANDLE_VALUE) return -1;
        n = snprintf(cmdline, sizeof cmdline, "\"%s\"", tool);
        if (n < 0 || (size_t)n >= sizeof cmdline) { CloseHandle(log); return -1; }
        p = (size_t)n;
        for (i = 1; argv[i] && p < sizeof cmdline; i++) {
            n = snprintf(cmdline + p, sizeof cmdline - p, " \"%s\"", argv[i]);
            if (n < 0 || (size_t)n >= sizeof cmdline - p) {
                CloseHandle(log);
                return -1;
            }
            p += (size_t)n;
        }
        memset(&si, 0, sizeof si);
        memset(&pi, 0, sizeof pi);
        si.cb = sizeof si;
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdError = log;
        si.hStdOutput = log;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        if (!CreateProcessA(NULL, cmdline, NULL, NULL, TRUE, 0, NULL, NULL,
                            &si, &pi)) {
            CloseHandle(log);
            return -1;
        }
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(log);
        return code == 0 ? 0 : 1;
    }
#else
    /* fork/execvp directly: no shell, so compiler paths and arguments
     * containing spaces or quotes survive on Linux/macOS/BSD. */
    pid_t pid;
    int status;
    pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int log = open(logpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (log >= 0) {
            dup2(log, STDOUT_FILENO);
            dup2(log, STDERR_FILENO);
            if (log > STDERR_FILENO) close(log);
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
#endif
}

/* ---- dynamic loading ---- */

void *mj_load_library(const char *path)
{
#ifdef _WIN32
    return (void *)LoadLibraryA(path);
#else
    return dlopen(path, RTLD_NOW | RTLD_LOCAL);
#endif
}

void *mj_load_symbol(void *lib, const char *name)
{
#ifdef _WIN32
    return (void *)GetProcAddress((HMODULE)lib, name);
#else
    return dlsym(lib, name);
#endif
}

void mj_load_error(char *err, size_t errsz)
{
    if (!err || !errsz) return;
#ifdef _WIN32
    {
        DWORD e = GetLastError();
        err[0] = 0;
        FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                       NULL, e, 0, err, (DWORD)errsz, NULL);
        err[errsz - 1] = 0;
        if (!err[0])
            snprintf(err, errsz, "Win32 error %lu", (unsigned long)e);
    }
#else
    {
        const char *m = dlerror();
        snprintf(err, errsz, "%s", m ? m : "dynamic load failed");
    }
#endif
}

/*
 * entry -> library association, so mj_unload(entry) can free the library.
 * ponytail: fixed 64 slots; a library beyond that simply stays loaded.
 */
#define MJ_MAX_LOADED 64
static struct {
    void *entry;
    void *lib;      /* library handle, or the allocation base for raw code */
    int raw;
} g_loaded[MJ_MAX_LOADED];
static int g_loaded_n;

void mj_keep(void *entry, void *lib)
{
    if (g_loaded_n >= MJ_MAX_LOADED) return;
    g_loaded[g_loaded_n].entry = entry;
    g_loaded[g_loaded_n].lib = lib;
    g_loaded[g_loaded_n].raw = 0;
    g_loaded_n++;
}

static void mj_keep_raw(void *entry, void *base)
{
    if (g_loaded_n >= MJ_MAX_LOADED) return;
    g_loaded[g_loaded_n].entry = entry;
    g_loaded[g_loaded_n].lib = base;
    g_loaded[g_loaded_n].raw = 1;
    g_loaded_n++;
}

static void mj_free_exec(void *base, size_t len)
{
#if defined(__APPLE__)
    pthread_jit_write_protect_np(1);
#endif
#ifdef _WIN32
    (void)len;
    VirtualFree(base, 0, MEM_RELEASE);
#else
    munmap(base, len);
#endif
}

void mj_unload(void *handle)
{
    int i;

    if (!handle) return;
    for (i = 0; i < g_loaded_n; i++) {
        if (g_loaded[i].entry == handle || g_loaded[i].lib == handle) {
            void *lib = g_loaded[i].lib;
            int raw = g_loaded[i].raw;
            g_loaded[i] = g_loaded[--g_loaded_n];
            if (raw) {
#ifdef _WIN32
                VirtualFree(lib, 0, MEM_RELEASE);
#else
                (void)lib; /* raw memory is kept for the process lifetime */
#endif
            } else {
#ifdef _WIN32
                FreeLibrary((HMODULE)lib);
#else
                dlclose(lib);
#endif
            }
            return;
        }
    }
#ifdef _WIN32
    FreeLibrary((HMODULE)handle);
#else
    dlclose(handle);
#endif
}

/* ---- RAW payloads: executable copy + relocations ---- */

void *mj_load_raw(const void *code, size_t code_len,
                  const void *reloc, size_t reloc_len,
                  const char *const *symbols, int nsymbols,
                  MjSymbolResolver resolve, void *opaque,
                  size_t entry_off, char *err, size_t errsz)
{
    unsigned char *mem;
    const unsigned char *r;
    size_t i;

    if (!code || !code_len || entry_off >= code_len) {
        if (err && errsz) snprintf(err, errsz, "raw: bad code range");
        return NULL;
    }
#ifdef _WIN32
    mem = (unsigned char *)VirtualAlloc(NULL, code_len, MEM_COMMIT | MEM_RESERVE,
                                       PAGE_EXECUTE_READWRITE);
#else
    {
        void *m = mmap(NULL, code_len, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MJ_MAP_ANON | MJ_MAP_JIT, -1, 0);
        mem = (m == MAP_FAILED) ? NULL : (unsigned char *)m;
    }
#endif
    if (!mem) {
        if (err && errsz) snprintf(err, errsz, "raw: cannot allocate executable memory");
        return NULL;
    }
#if defined(__APPLE__)
    /* Apple Silicon W^X: MAP_JIT pages need the write-protect toggle
     * around every write (no-op on Intel macOS). */
    pthread_jit_write_protect_np(0);
#endif
    memcpy(mem, code, code_len);

    r = (const unsigned char *)reloc;
    for (i = 0; i + 16 <= reloc_len; i += 16) {
        uint32_t hdr[4], off, type, sym, addend, patch;
        void *addr;

        memcpy(hdr, r + i, sizeof hdr);
        off = hdr[0]; type = hdr[1]; sym = hdr[2]; addend = hdr[3];
        if ((size_t)off + 4 > code_len) {
            if (err && errsz) snprintf(err, errsz, "raw: relocation %u out of range", off);
            mj_free_exec(mem, code_len);
            return NULL;
        }
        if (symbols == NULL || (int)sym >= nsymbols || !resolve) {
            if (err && errsz) snprintf(err, errsz, "raw: bad symbol index %u", sym);
            mj_free_exec(mem, code_len);
            return NULL;
        }
        addr = resolve(symbols[sym], opaque);
        if (!addr) {
            if (err && errsz) snprintf(err, errsz, "raw: unresolved symbol %s", symbols[sym]);
            mj_free_exec(mem, code_len);
            return NULL;
        }
        if (type == 0)
            patch = (uint32_t)((uintptr_t)addr + addend);
        else if (type == 1)
            patch = (uint32_t)((intptr_t)addr + (int32_t)addend -
                              (intptr_t)(mem + off + 4));
        else {
            if (err && errsz) snprintf(err, errsz, "raw: unknown relocation type %u", type);
            mj_free_exec(mem, code_len);
            return NULL;
        }
        memcpy(mem + off, &patch, 4);
    }

#if defined(__APPLE__)
    pthread_jit_write_protect_np(1);
    __builtin___clear_cache((char *)mem, (char *)mem + code_len);
#endif
    mj_keep_raw(mem + entry_off, mem);
    return mem + entry_off;
}

/* bp_coop.c - Boiling Point co-op, phase 0 connection test.
 *
 * Built as dinput.dll and placed next to Xenus.exe. vital.dll imports DINPUT.dll, so Windows loads
 * this file at game start. DirectInputCreateA is passed through to the real system dinput.dll.
 *
 * What it does:
 *  - Hooks stGetCmdLine (vital.dll) as imported by game.dll. gameLaunch() reads its options through
 *    it, and New Game always resets the command line to "map\world.map". We append
 *    "-CTFSERVER ..." (host) or "-CONNECT <ip>" (join) from bp_coop.ini.
 *  - Optional: allow_two_instances=1 renames the "XenusMutex" so two copies can run on one PC.
 *  - Logs everything to CoopTest\bp_coop.log.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <tlhelp32.h>
#include <intrin.h>
#pragma intrinsic(_ReturnAddress)
double __cdecl sqrt(double);

static char g_dir[MAX_PATH];      /* game folder, with trailing backslash */
static char g_ini[MAX_PATH];
static FILE *g_log;
static char g_mode[16];           /* off / host / join */
static char g_ip[64];
static char g_name[32];
static int  g_maxplayers;
static int  g_two;
static int  g_hooked_cmd;
static int  g_hooked_mutex;

static void logf(const char *fmt, ...)
{
    va_list ap; SYSTEMTIME st;
    static CRITICAL_SECTION cs; static LONG init;
    if (!g_log) return;
    if (!InterlockedExchange(&init, 1)) InitializeCriticalSection(&cs);
    EnterCriticalSection(&cs);
    GetLocalTime(&st);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
    fputc('\n', g_log); fflush(g_log);
    LeaveCriticalSection(&cs);
}

/* ---- pass-through of the real dinput.dll ---- */
typedef HRESULT (WINAPI *fn_DICreateA)(HINSTANCE, DWORD, LPVOID *, LPUNKNOWN);
static HMODULE g_real;
static fn_DICreateA g_real_create;

static void load_real(void)
{
    char p[MAX_PATH];
    if (g_real) return;
    GetSystemDirectoryA(p, MAX_PATH);      /* SysWOW64 for a 32-bit process */
    strcat(p, "\\dinput.dll");
    g_real = LoadLibraryA(p);
    if (g_real) g_real_create = (fn_DICreateA)GetProcAddress(g_real, "DirectInputCreateA");
    logf("real dinput: %s -> %p / %p", p, (void *)g_real, (void *)g_real_create);
}

/* ---- IAT patching ---- */
static void **find_iat(HMODULE mod, const char *dll, const char *func)
{
    BYTE *b = (BYTE *)mod;
    IMAGE_NT_HEADERS *nt;
    IMAGE_IMPORT_DESCRIPTOR *d;
    DWORD rva;
    if (!b) return NULL;
    nt = (IMAGE_NT_HEADERS *)(b + ((IMAGE_DOS_HEADER *)b)->e_lfanew);
    rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (!rva) return NULL;
    for (d = (IMAGE_IMPORT_DESCRIPTOR *)(b + rva); d->Name; d++) {
        IMAGE_THUNK_DATA *names, *addrs;
        if (_stricmp((char *)(b + d->Name), dll)) continue;
        names = (IMAGE_THUNK_DATA *)(b + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        addrs = (IMAGE_THUNK_DATA *)(b + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, addrs++) {
            IMAGE_IMPORT_BY_NAME *n;
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            n = (IMAGE_IMPORT_BY_NAME *)(b + names->u1.AddressOfData);
            if (!strcmp((char *)n->Name, func)) return (void **)&addrs->u1.Function;
        }
    }
    return NULL;
}

static void **find_iat_ord(HMODULE mod, const char *dll, WORD ord)
{
    BYTE *b = (BYTE *)mod;
    IMAGE_NT_HEADERS *nt;
    IMAGE_IMPORT_DESCRIPTOR *d;
    DWORD rva;
    if (!b) return NULL;
    nt = (IMAGE_NT_HEADERS *)(b + ((IMAGE_DOS_HEADER *)b)->e_lfanew);
    rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (!rva) return NULL;
    for (d = (IMAGE_IMPORT_DESCRIPTOR *)(b + rva); d->Name; d++) {
        IMAGE_THUNK_DATA *names, *addrs;
        if (_stricmp((char *)(b + d->Name), dll)) continue;
        names = (IMAGE_THUNK_DATA *)(b + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        addrs = (IMAGE_THUNK_DATA *)(b + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, addrs++)
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal) && IMAGE_ORDINAL(names->u1.Ordinal) == ord)
                return (void **)&addrs->u1.Function;
    }
    return NULL;
}

static void *patch_iat(void **slot, void *fn)
{
    DWORD old; void *prev;
    if (!slot) return NULL;
    VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old);
    prev = *slot; *slot = fn;
    VirtualProtect(slot, sizeof(void *), old, &old);
    return prev;
}

/* ---- stGetCmdLine hook ---- */
typedef void (__cdecl *fn_getcmd)(char *);
static fn_getcmd o_getcmd;

static void __cdecl hook_getcmd(char *out)
{
    char extra[256] = "";
    o_getcmd(out);
    logf("gameLaunch: original command line = \"%s\"", out);
    if (!_stricmp(g_mode, "host")) {
        sprintf(extra, " -CTFSERVER -MAXPLAYERS %d -SERVERNAME COOP -NAME %s", g_maxplayers, g_name);
    } else if (!_stricmp(g_mode, "join")) {
        /* -CONNECT takes everything after it, so it must be last */
        sprintf(extra, " -NAME %s -CONNECT %s", g_name, g_ip);
        /* "Load Game" passes an empty command line, and without a map the client never connects */
        if (!out[0]) { strcpy(out, "map\\world.map"); logf("gameLaunch: client had no map (Load Game), using map\\world.map"); }
    }
    if (extra[0] && !strstr(out, "-CTFSERVER") && !strstr(out, "-CONNECT") &&
        !strstr(out, "-ctfserver") && !strstr(out, "-connect")) {
        strcat(out, extra);   /* gameLaunch's buffer is 1024 bytes */
    }
    logf("gameLaunch: command line used    = \"%s\"", out);
}

/* ---- stStartGame hook ----
 * gameLaunch sets game.dll's mode byte (RVA 0x11F21C): 0 = single player, 1 = (deathmatch?), 2 = CTF.
 * -CTFSERVER / -CONNECT set it to 2, which enables the network but also makes the game look for CTF
 * spawn points (type 2/3), which the campaign world does not have. By the time stStartGame is called
 * the network is already switched on, so we put the byte back to 0: campaign spawns and rules. */
#define GAME_MODE_RVA 0x11F21C
typedef int (__cdecl *fn_startgame)(void);
static fn_startgame o_startgame;
static int g_keep_ctf;

static int __cdecl hook_startgame(void)
{
    BYTE *mode = (BYTE *)GetModuleHandleA("game.dll") + GAME_MODE_RVA;
    int r;
    logf("stStartGame: game mode byte = %d", *mode);
    /* only the host: a joining client keeps mode 2 so it takes all entities from the server
     * instead of loading the campaign's objects itself (that clashed and crashed clNetworkFrame) */
    if (!g_keep_ctf && !_stricmp(g_mode, "host") && *mode == 2) {
        *mode = 0;
        logf("stStartGame: game mode byte set to 0 (campaign rules, network stays on)");
    }
    /* client: entity data is written and read with code that branches on this byte, so the client should use
     * the same value as the host (0). bp_coop.ini client_mode_byte=2 restores the old behaviour. */
    if (!_stricmp(g_mode, "join")) {
        int want = GetPrivateProfileIntA("coop", "client_mode_byte", 0, g_ini);
        if (*mode != want) { logf("stStartGame: client game mode byte %d -> %d (same as host)", *mode, want); *mode = (BYTE)want; }
    }
    /* gameNewFrame runs the campaign systems (missions, scenario, game time, AI, ...) only when
     * stMode is 1 (single player) or 2. A host runs as stMode 3 (server), so the world never
     * starts streaming and the loading screen hangs. Make the "== 2" test read "== 3" on the host. */
    if (!_stricmp(g_mode, "host")) {
        BYTE *p = (BYTE *)GetModuleHandleA("game.dll") + 0x13F14;
        static const BYTE want[] = { 0x83, 0xF8, 0x01, 0x74, 0x09, 0x83, 0xF8, 0x02, 0x0F, 0x85 };
        if (!memcmp(p, want, sizeof want)) {
            DWORD old;
            VirtualProtect(p + 7, 1, PAGE_EXECUTE_READWRITE, &old);
            p[7] = 0x03;
            VirtualProtect(p + 7, 1, old, &old);
            logf("gameNewFrame: campaign systems enabled for server mode (stMode 3)");
        } else logf("gameNewFrame patch: bytes differ, not patched");
    } else if (!_stricmp(g_mode, "join") && !GetPrivateProfileIntA("coop", "client_campaign", 0, g_ini)) {
        /* the host runs the story (missions, dialogs, intro cutscene, AI); the client must not run its own copy.
         * cmp eax,2 -> cmp eax,0x7F so stMode 2 skips the campaign block. */
        BYTE *p = (BYTE *)GetModuleHandleA("game.dll") + 0x13F14;
        static const BYTE want[] = { 0x83, 0xF8, 0x01, 0x74, 0x09, 0x83, 0xF8, 0x02, 0x0F, 0x85 };
        if (!memcmp(p, want, sizeof want)) {
            DWORD old;
            VirtualProtect(p + 7, 1, PAGE_EXECUTE_READWRITE, &old);
            p[7] = 0x7F;
            VirtualProtect(p + 7, 1, old, &old);
            logf("gameNewFrame: campaign systems off on the client (host runs the story)");
        } else logf("gameNewFrame client patch: bytes differ, not patched");
    }
    r = o_startgame();
    logf("stStartGame returned %d", r);
    return r;
}

/* ---- CreateMutexA hook (two copies on one PC) ---- */
typedef HANDLE (WINAPI *fn_mutex)(LPSECURITY_ATTRIBUTES, BOOL, LPCSTR);
static fn_mutex o_mutex;

static HANDLE WINAPI hook_mutex(LPSECURITY_ATTRIBUTES sa, BOOL own, LPCSTR name)
{
    char n[64];
    if (name && !strcmp(name, "XenusMutex")) {
        sprintf(n, "XenusMutex_%lu", GetCurrentProcessId());
        logf("XenusMutex renamed to %s (two instances allowed)", n);
        return o_mutex(sa, own, n);
    }
    return o_mutex(sa, own, name);
}

/* ---- bind hook (join mode): the engine always binds UDP 15011. On one PC the host already has it,
 * so the joining copy uses 15012 (or port from bp_coop.ini client_port). The server answers to the
 * packet's source address, so the client's own port does not need to be 15011. ---- */
typedef int (WINAPI *fn_bind)(UINT_PTR, const struct sockaddr *, int);
static fn_bind o_bind;
static int g_client_port;

static int WINAPI hook_bind(UINT_PTR s, const struct sockaddr *a, int len)
{
    if (a && len >= 16 && a->sa_family == 2 /* AF_INET */) {
        struct sockaddr copy = *a;
        BYTE *pp = (BYTE *)copy.sa_data;
        int port = (pp[0] << 8) | pp[1];
        if (port == 15011 && g_client_port) {
            pp[0] = (BYTE)(g_client_port >> 8); pp[1] = (BYTE)g_client_port;
            logf("bind: UDP port 15011 -> %d (join mode)", g_client_port);
            return o_bind(s, &copy, len);
        }
    }
    return o_bind(s, a, len);
}

/* ---- CreateFileA hook (two copies on one PC): the engine opens resource.qrc etc. without read
 * sharing, so a second copy cannot open them. Add FILE_SHARE_READ to read-only opens. ---- */
typedef HANDLE (WINAPI *fn_createfile)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
static fn_createfile o_createfile;

static HANDLE WINAPI hook_createfile(LPCSTR n, DWORD acc, DWORD share, LPSECURITY_ATTRIBUTES sa,
                                     DWORD disp, DWORD flags, HANDLE tmpl)
{
    HANDLE h;
    share |= FILE_SHARE_READ | FILE_SHARE_WRITE;
    h = o_createfile(n, acc, share, sa, disp, flags, tmpl);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND)
            logf("CreateFileA failed: %s acc=%08lX share=%lX disp=%lu err=%lu", n ? n : "?", acc, share, disp, e);
        SetLastError(e);
    }
    return h;
}

static void hook_createfile_all(void)
{
    /* every module in the game folder that imports CreateFileA */
    HMODULE self = NULL; MODULEENTRY32 me; HANDLE snap;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)hook_createfile, &self);
    if (!o_createfile) o_createfile = (fn_createfile)GetProcAddress(GetModuleHandleA("kernel32.dll"), "CreateFileA");
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return;
    me.dwSize = sizeof me;
    for (BOOL ok = Module32First(snap, &me); ok; ok = Module32Next(snap, &me)) {
        void **slot;
        if (me.hModule == self || _strnicmp(me.szExePath, g_dir, strlen(g_dir))) continue;
        slot = find_iat(me.hModule, "kernel32.dll", "CreateFileA");
        if (slot && *slot != (void *)hook_createfile) {
            patch_iat(slot, (void *)hook_createfile);
            logf("CreateFileA read-sharing hook: %s", me.szModule);
        }
    }
    CloseHandle(snap);
}

/* ---- host loading a save: LoadGameChecked (Xenus.exe) calls gameLaunch (server start, stMode 3) and then
 * lsmLoadFile, which restores the save and leaves the engine in single player (stMode 1). Put it back. ---- */
typedef int (__cdecl *fn_lsmload)(char *);
static fn_lsmload o_lsmload;
static int pid_sweep(const char *why);

static int __cdecl hook_lsmload(char *file)
{
    int r, *mode = (int *)GetProcAddress(GetModuleHandleA("vital.dll"), "?stMode@@3HA"), before;
    before = mode ? *mode : -1;
    if (!_stricmp(g_mode, "join")) {
        /* a client takes the world from the host; loading its own save would make it a separate game
         * (and it hung before). Skip it, so "Load Game" on the client acts like New Game. */
        logf("lsmLoadFile(%s) skipped on the client: the world comes from the host", file ? file : "(null)");
        return 1;
    }
    r = o_lsmload(file);
    logf("lsmLoadFile(%s) = %d, stMode %d -> %d", file ? file : "(null)", r, before, mode ? *mode : -1);
    if (mode && *mode == 1) {
        *mode = 3;
        logf("save loaded: stMode set back to 3 (server) so players can join");
    }
    if (mode && *mode == 3) pid_sweep("after save load");
    return r;
}

/* ---- guest spawn fallback: gameSvAttach (game.dll, thunk +0x16250 -> body +0xE030) spawns a joining
 * player at a start point of the "birth" map part. After a save load that part is not loaded, the list is
 * empty and the guest is refused. Then we create the guest's player next to the host's character, using the
 * same steps the game does (new pid, NETMSG 's' create-player, svSetFocus). ---- */
#define ATTACH_THUNK 0x16250
#define ATTACH_BODY  0x0E030
typedef int  (__cdecl *fn_attach)(int);
typedef int  (__cdecl *fn_i_i)(int);
typedef void (__cdecl *fn_bpinit)(void *, void *);
typedef void (__cdecl *fn_bpwrite)(void *, void *, int);
typedef void (__cdecl *fn_bporigin)(void *, float *);
typedef void (__cdecl *fn_bpangle)(void *, float);
typedef void (__cdecl *fn_svsend)(unsigned char, unsigned char, void *);
typedef void (__cdecl *fn_svfocus)(unsigned short, int, int);
static fn_attach o_attach;

static int g_attach_logged[32];
static int g_spawn_near_host;   /* ini spawn_near_host: 1 = old behaviour, guest appears next to the host */

/* vital.dll helpers, looked up once */
static struct {
    int ok, *mode; BYTE *machine; char *cur_wclient; void **sv_ent, **smptr;
    fn_i_i getpid, clfocus; fn_bpinit bpinit; fn_bpwrite bpwrite; fn_bporigin bporigin; fn_bpangle bpangle;
    fn_svsend svsend; fn_svfocus svfocus;
    BYTE *sv_bits; void **cl_ent;     /* sv_bits[pid][31]: per machine (column = machine-1) */
} V;
static int vital_load(void);

/* EN_GetFreePID(2) skips a global pid (1..0xC00) when any active machine still has bit 2 set for it in
 * sv_bits. After a save load these bits are left over from the entities that were replaced, so every
 * global pid looks taken ("Error, too many entities!!!"), the guest got pid 0 and the host crashed.
 * Clear the bits of pids that have no server entity. Pass 1 only touches pids the local client has no
 * entity for either; pass 2 (only if pass 1 freed too little) clears the rest. Returns the free count. */
static int pid_sweep(const char *why)
{
    int pid, c, pass, cleared[31], freed = 0, still = 0;
    if (!vital_load()) return -1;
    for (pass = 1; pass <= 2; pass++) {
        memset(cleared, 0, sizeof cleared);
        for (pid = 1; pid <= 0xC00; pid++) {
            BYTE *row = V.sv_bits + pid * 31, any = 0;
            if (V.sv_ent[pid]) continue;
            if (pass == 1 && V.cl_ent[pid]) continue;
            for (c = 0; c < 30; c++) {
                if (!(row[c] & 2)) continue;
                any = 1; cleared[c]++;
                row[c] = 0;
            }
            (void)any;
        }
        freed = 0; still = 0;
        for (pid = 1; pid <= 0xC00; pid++) {
            BYTE b = 0;
            if (V.sv_ent[pid]) continue;
            for (c = 0; c < 30; c++) if (*(int *)(V.machine + (c + 1) * 0xd8c + 4) == 2) b |= V.sv_bits[pid * 31 + c];
            if (b & 2) still++; else freed++;
        }
        {
            char s[256]; int n = 0;
            s[0] = 0;
            for (c = 0; c < 30; c++) if (cleared[c] && n < 230) n += wsprintfA(s + n, " m%d:%d", c + 1, cleared[c]);
            logf("pid sweep (%s) pass %d: cleared stale bits%s; free global pids now %d, still blocked %d",
                 why, pass, n ? s : " (none)", freed, still);
        }
        if (freed >= 64) break;
    }
    return freed;
}

static int vital_load(void)
{
    HMODULE v = GetModuleHandleA("vital.dll");
    if (V.ok) return 1;
    if (!v) return 0;
#define GP(dst, name) if (!(*(void **)&(dst) = (void *)GetProcAddress(v, name))) { logf("vital export missing: %s", name); return 0; }
    GP(V.mode, "?stMode@@3HA");
    GP(V.machine, "?machine@@3PAUt_machine@@A");
    GP(V.cur_wclient, "?cur_wclient@@3DA");
    GP(V.sv_ent, "?sv_ent@@3PAPAVt_entity@@A");
    GP(V.smptr, "?SmPtr@@3PAPAVt_staticmesh@@A");
    GP(V.getpid, "EN_GetFreePID");               /* exported undecorated */
    GP(V.clfocus, "clGetFocus");                 /* exported undecorated */
    GP(V.bpinit, "?bpInit@@YAXPAUt_bitptr@@PAX@Z");
    GP(V.bpwrite, "?bpWrite@@YAXPAUt_bitptr@@PAXH@Z");
    GP(V.bporigin, "?bpWriteOrigin@@YAXPAUt_bitptr@@QAM@Z");
    GP(V.bpangle, "?bpWriteAngle@@YAXPAUt_bitptr@@M@Z");
    GP(V.svsend, "?svSendMessage@@YAXEEPAUt_bitptr@@@Z");
    GP(V.svfocus, "?svSetFocus@@YAXGHH@Z");
    GP(V.sv_bits, "?sv_bits@@3PAY0BP@EA");
    GP(V.cl_ent, "?cl_ent@@3PAPAVt_entity@@A");
#undef GP
    V.ok = 1;
    return 1;
}

/* the host's own character (server-side entity), or NULL */
static BYTE *host_player(void)
{
    int hp = V.clfocus(10);
    BYTE *e = (hp > 0 && hp < 4096) ? (BYTE *)V.sv_ent[hp] : NULL;
    return (e && *(DWORD *)(e + 8) == 0x706c6179) ? e : NULL;     /* 'play' */
}

static BYTE *player_info(int mid)  /* game.dll table: team byte, name at +1, player pid (short) at +0x100 */
{
    return (BYTE *)GetModuleHandleA("game.dll") + 0x11D12C + mid * 0x110;
}

static int __cdecl hook_attach(int mid)
{
    BYTE *game = (BYTE *)GetModuleHandleA("game.dll"), *info = player_info(mid), *host;
    int r, birth = *(int *)(game + 0x116CE4), pid, i, quiet;   /* +0x116CE4 = mapGetBirthSMID() */
    float pos[3]; BYTE bp[64], buf[256], nl, zero = 0;

    if (!vital_load()) return o_attach(mid);
    quiet = mid >= 0 && mid < 32 && g_attach_logged[mid] > 3;   /* the engine retries every frame */
    if (mid >= 2 && mid < 32 && !g_attach_logged[mid] && *V.mode == 3) pid_sweep("guest attach");
    if (mid >= 2 && *V.mode == 3 && game[0x11F21C] == 0 && birth >= 0 && !V.smptr[birth] && !g_spawn_near_host) {
        /* load the New Game start area on the host (the client loads it before it connects), so the
         * game's own spawn code can place the guest there. Spawning in an area the client has not
         * loaded yet crashed the host's renderer ("Invalid object pId ... rooms objects list"). */
        typedef void (__cdecl *fn_loadsm)(unsigned long);
        fn_loadsm loadsm = (fn_loadsm)GetProcAddress((HMODULE)game, "?mapLoadSM@@YAXK@Z");
        if (loadsm) {
            loadsm((unsigned long)birth);
            if (!quiet) logf("gameSvAttach(machine %d): loaded start area %d on the host: %s", mid, birth,
                             V.smptr[birth] ? "ok" : "still not loaded");
        } else if (!quiet) logf("mapLoadSM export missing");
    }
    if (mid >= 2 && *V.mode == 3 && game[0x11F21C] == 0 && birth >= 0 && !V.smptr[birth]) {
        /* the game would "succeed" but never create the player (SmPtr[birth]=NULL); do it ourselves */
        if (!quiet) logf("gameSvAttach(machine %d): birth map part %d not loaded, using spawn fallback", mid, birth);
        r = 0;
    } else {
        r = o_attach(mid);
        if (!quiet) logf("gameSvAttach(machine %d) = %d", mid, r);
    }
    if (mid >= 0 && mid < 32) g_attach_logged[mid]++;
    if (r || mid < 2 || mid > 30 || *V.mode != 3 || game[0x11F21C] != 0) return r;
    host = host_player();
    if (!host) { if (!quiet) logf("spawn fallback: host character not found"); return r; }
    memcpy(pos, host + 0x20, sizeof pos);
    pos[0] += 150.0f;                                  /* a step to the side of the host */

    pid = V.getpid(2);
    if (pid <= 0 || pid > 0xC00) {
        pid_sweep("guest spawn");
        pid = V.getpid(2);
    }
    if (pid <= 0 || pid > 0xC00) {
        /* never hand out pid 0: that crashed the host (t_car::svRcvMsg). Refuse; the engine retries. */
        if (!quiet) logf("spawn fallback: no free entity id for %s (machine %d), not spawning yet", (char *)info + 1, mid);
        return 0;
    }

    /* tell the other players "<name> joined" (message 0x81, same layout as the game) */
    for (nl = 0; info[1 + nl] && nl < 200; nl++) {}
    memset(bp, 0, sizeof bp); V.bpinit(bp, buf);
    V.bpwrite(bp, &zero, 5); V.bpwrite(bp, info, 8); V.bpwrite(bp, &nl, 8); V.bpwrite(bp, info + 1, nl * 8);
    for (i = 1; i < 31; i++)
        if (i != mid && *(int *)(V.machine + i * 0xd8c + 4) == 2) V.svsend((unsigned char)i, 0x81, bp);

    *(int *)(V.machine + mid * 0xd8c + 4) = 2;
    *V.cur_wclient = (char)(mid - 1);
    *(short *)(info + 0x100) = (short)pid;
    memset(bp, 0, sizeof bp); V.bpinit(bp, buf);
    V.bpwrite(bp, &pid, 16); V.bporigin(bp, pos); V.bpangle(bp, 0.0f);
    V.svsend((unsigned char)mid, 's', bp);             /* NETMSG_CREATEPLAYER */
    V.svfocus((unsigned short)mid, 4, pid); V.svfocus((unsigned short)mid, 1, pid);
    V.svfocus((unsigned short)mid, 0, pid); V.svfocus((unsigned short)mid, 10, pid);
    logf("spawn fallback: created player pid %d for %s (machine %d) next to the host at %.0f %.0f %.0f",
         pid, (char *)info + 1, mid, pos[0], pos[1], pos[2]);
    g_attach_logged[mid] = 0;
    return 1;
}

/* host hotkey F8: move every guest's character next to the host (main thread, from net_check) */
static volatile LONG g_bring_guests;
static int g_admin_on, g_inited15;
static void admin_push(const char *s);

static void bring_guests(void)
{
    BYTE *host, *g; int mid, pid, n = 0; float pos[3];
    if (!vital_load() || !(host = host_player())) { logf("F8: host character not found"); return; }
    for (mid = 2; mid < 31; mid++) {
        if (*(int *)(V.machine + mid * 0xd8c + 4) != 2) continue;
        pid = *(short *)(player_info(mid) + 0x100);
        g = (pid > 0 && pid < 4096) ? (BYTE *)V.sv_ent[pid] : NULL;
        if (!g || *(DWORD *)(g + 8) != 0x706c6179) continue;
        memcpy(pos, host + 0x20, sizeof pos); pos[0] += 150.0f + 100.0f * n;
        memcpy(g + 0x20, pos, sizeof pos);                         /* same fields the game's own teleport sets */
        if (*(BYTE **)(g + 0x928) && !IsBadWritePtr(*(BYTE **)(g + 0x928) + 0xfc, 12))
            memcpy(*(BYTE **)(g + 0x928) + 0xfc, pos, sizeof pos);
        logf("F8: moved %s (pid %d) to the host", (char *)player_info(mid) + 1, pid);
        n++;
    }
    if (!n) logf("F8: no guest characters to move");
}

static DWORD WINAPI hotkey_thread(LPVOID u)
{
    int was = 0;
    for (;;) {
        DWORD fgpid = 0; int down;
        Sleep(50);
        GetWindowThreadProcessId(GetForegroundWindow(), &fgpid);
        down = fgpid == GetCurrentProcessId() && (GetAsyncKeyState(VK_F8) & 0x8000);
        if (down && !was) InterlockedExchange(&g_bring_guests, 1);
        was = down;
    }
}

static void hook_attach_install(void)
{
    BYTE *game = (BYTE *)GetModuleHandleA("game.dll"), *p; DWORD old;
    static const BYTE want[] = { 0xE9, 0xDB, 0x7D, 0xFF, 0xFF };
    if (!game) return;
    p = game + ATTACH_THUNK;
    if (memcmp(p, want, sizeof want)) { logf("gameSvAttach thunk bytes differ, spawn fallback off"); return; }
    o_attach = (fn_attach)(game + ATTACH_BODY);
    VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old);
    *(DWORD *)(p + 1) = (DWORD)((BYTE *)hook_attach - (p + 5));
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    logf("gameSvAttach hooked (spawn fallback)");
}

/* ---- client: do not create world entities locally. When the client loads a map area, its NPCs,
 * bodies etc. were created on the client, sent to the host as the guest's own entities, and clashed
 * with the host's entities (same pids, different things) -> desync and crashes. The host already sends
 * the client its own copies. Only the guest's own player ('play') is still created locally. ---- */
typedef void (__cdecl *fn_create)(int, unsigned char *);
typedef long (__cdecl *fn_buftype)(unsigned char *);
static fn_create o_svcreate, o_stcreate;
static fn_buftype g_buftype;
static int g_blocked_creates;

static int create_allowed(unsigned char *buf, const char *who)
{
    int *mode = (int *)GetProcAddress(GetModuleHandleA("vital.dll"), "?stMode@@3HA");
    long t;
    if (!mode || *mode == 1 || *mode == 3 || !g_buftype || !buf) return 1;   /* not connected as a client */
    t = g_buftype(buf);
    if (t == 0x706c6179) return 1;                                            /* 'play' */
    g_blocked_creates++;
    if (g_blocked_creates <= 20 || g_blocked_creates % 500 == 0)
        logf("client: blocked %s of a '%.4s' entity (stMode %d, %d blocked so far)", who, (char *)&t, *mode, g_blocked_creates);
    return 0;
}
static void __cdecl hook_svcreate(int a, unsigned char *b) { if (create_allowed(b, "svCreateEntity")) o_svcreate(a, b); }
static void __cdecl hook_stcreate(int a, unsigned char *b) { if (create_allowed(b, "stCreateEntity")) o_stcreate(a, b); }

static void hook_client_creates(HMODULE game)
{
    void **s1 = find_iat(game, "vital.dll", "?svCreateEntity@@YAXHPAE@Z");
    void **s2 = find_iat(game, "vital.dll", "?stCreateEntity@@YAXHPAE@Z");
    g_buftype = (fn_buftype)GetProcAddress(GetModuleHandleA("vital.dll"), "?pwGetBufferType@@YAJPAE@Z");
    if (s1) o_svcreate = (fn_create)patch_iat(s1, (void *)hook_svcreate);
    if (s2) o_stcreate = (fn_create)patch_iat(s2, (void *)hook_stcreate);
    logf("client: entity creation filter %s (sv %s, st %s)", g_buftype ? "on" : "OFF (pwGetBufferType missing)",
         s1 ? "hooked" : "not found", s2 ? "hooked" : "not found");
}

/* ---- client send filter: on a client (stMode 4) the engine sends every networked entity it has to the
 * host (svNetworkSndFrame, vital+0x406F0, called from svNewFrame at vital+0x420E4). Entities the client
 * made itself from map areas (NPCs, bodies, breakables...) have pids that mean other things on the host.
 * Before each send, clear the "to server" bits (sv_bits column 0) of everything except the entities the
 * guest controls (its focus pids: player, or a vehicle it drives). They still exist locally. ---- */
#define SND_CALL 0x420E4
#define SND_FUNC 0x406F0
typedef void (__cdecl *fn_void)(void);
static fn_void o_sndframe;
static int g_snd_cleared_log;

/* ---- client "world ready": Xenus draws the LOADING screen instead of the HUD while byte Xenus+0xDE3928 is 0
 * (VCB_DrawHUD). It is set to 1 by pipeline message 0x80FC (VCB_PipeLine), which game.dll sends only from
 * gameLoad (a real save load) or scenaryNewFrame (New Game intro). A client runs neither, so it loaded forever.
 * Once the client has its player, send 0x80FC ourselves (repeat every 2 s until the flag is set). ---- */
typedef int (__cdecl *fn_msgout)(int, int, void *, void *);
typedef void (__cdecl *fn_kmen)(int);
static int g_world_ready_on = 1;
static void client_world_ready(void)
{
    static DWORD last; static int tries; static fn_msgout msgout; static fn_kmen kmen;
    BYTE *flag = (BYTE *)GetModuleHandleA(NULL) + 0xDE3928;
    int f; DWORD now;
    if (!g_world_ready_on || *flag) return;
    f = V.clfocus(10);
    if (f <= 0 || f >= 4096 || !V.sv_ent[f]) return;
    now = GetTickCount();
    if (last && now - last < 2000) return;
    last = now;
    if (!msgout) {
        HMODULE v = GetModuleHandleA("vital.dll");
        msgout = (fn_msgout)GetProcAddress(v, "msgSendOutside");
        if (!msgout) msgout = (fn_msgout)GetProcAddress(v, (LPCSTR)669);
        kmen = (fn_kmen)GetProcAddress(v, "kmEnable");
        if (!msgout) { logf("client world ready: msgSendOutside not found"); g_world_ready_on = 0; return; }
    }
    if (kmen) kmen(1);
    msgout(3, 0x80FC, 0, 0);
    tries++;
    logf("client world ready: sent 0x80FC (player pid %d), loading flag now %d, try %d", f, *flag, tries);
}

/* 0.15.2 host: after a host New Game the game kept drawing the loading screen over the running world
 * (the flag stayed 0: the New Game intro script only sends 0x80FC in its single-player branch). If the
 * host's player has existed for 20 s and the flag is still 0, send it like the client does. */
static void host_world_ready(void)
{
    static DWORD seen; BYTE *flag = (BYTE *)GetModuleHandleA(NULL) + 0xDE3928; int f = V.clfocus(10);
    if (!g_world_ready_on || *flag || f <= 0 || f >= 4096 || !V.sv_ent[f]) { if (*flag) seen = 0; return; }
    if (!seen) { seen = GetTickCount(); return; }
    if (GetTickCount() - seen < 20000) return;
    logf("host world ready: loading screen still up 20 s after our player %d appeared, sending 0x80FC", f);
    seen = GetTickCount() - 18000;   /* retry every 2 s */
    client_world_ready();
}

/* 0.15.3 host: after the New Game intro the host was thrown back to the main menu (the New Game page) and
 * could not leave it. game.dll scenaryNextMovie / scenarySkipMovie send pipeline 0x808F ("campaign over,
 * back to menu": Xenus sets the menu flags and clears stOpen_called, so Esc cannot resume) when the
 * scenario step (game +0x7F585C) is 0xF. In server mode it is 0xF after the intro. The host never wants
 * that message in co-op: game.dll's msgSendOutside import is wrapped and 0x808F is dropped (and the pause
 * that comes with it undone). */
typedef void (__cdecl *fn_pause)(BYTE, int);
static fn_msgout o_gmsgout; static fn_pause g_stpause;
static DWORD g_fade_t; static int g_fade_black;
static int __cdecl my_game_msgout(int a, int msg, void *p1, void *p2)
{
    static WORD seen[256]; static int nseen;
    if (a == 3 && msg == 0x806B) {             /* 0.16.6: fade to black (p1 0) / back in (p1 1) */
        static int flogs; g_fade_black = p1 == 0; g_fade_t = GetTickCount();
        if (*V.mode == 4 && flogs++ < 40) logf("guest: screen fade %s (%p)", p1 ? "in" : "out to black", p2);
    }
    if (*V.mode == 3 && a == 3 && msg >= 0x8000 && msg < 0x8100) {
        int k; for (k = 0; k < nseen; k++) if (seen[k] == msg) break;
        if (k == nseen && nseen < 256) {
            BYTE *g = (BYTE *)GetModuleHandleA("game.dll");
            seen[nseen++] = (WORD)msg;
            logf("host: game -> Xenus message 0x%X (%p, %p) first seen, scenario step %d", msg, p1, p2, *(int *)(g + 0x7F585C));
        }
    }
    /* 0.15.4: 0x807C = in-game menu (gameNewFrame, when game key 0x71 reads as pressed). On the host it
     * fired by itself right after the New Game intro. Only let it through when Esc/F10 is really down. */
    if (msg == 0x807C && *V.mode == 3 && !(GetAsyncKeyState(VK_ESCAPE) & 0x8000) && !(GetAsyncKeyState(VK_F10) & 0x8000)) {
        static int logs;
        if (logs++ < 10) logf("host: dropped menu message 0x807C (no menu key held), game unpaused");
        if (g_stpause) g_stpause(0, 0);
        return 0;
    }
    if (msg == 0x808F && *V.mode == 3) {
        BYTE *g = (BYTE *)GetModuleHandleA("game.dll");
        logf("host: dropped 'back to main menu' (0x808F) from the intro script, scenario step %d/%d",
             *(int *)(g + 0x7F585C), *(int *)(g + 0x7F5860));
        if (g_stpause) g_stpause(0, 0);
        return 0;
    }
    return o_gmsgout(a, msg, p1, p2);
}
static void hook_game_msgout(BYTE *g)
{
    BYTE *c = g + 0xC44DA; void **slot; DWORD old;
    if (c[0] != 0xFF || c[1] != 0x15) { logf("host: msgSendOutside call bytes differ, menu fix off"); return; }
    slot = *(void ***)(c + 2);
    if (IsBadReadPtr(slot, 4) || *slot == (void *)my_game_msgout) return;
    g_stpause = (fn_pause)GetProcAddress(GetModuleHandleA("vital.dll"), "?stSetPause@@YAXEH@Z");
    if (!g_stpause) g_stpause = (fn_pause)GetProcAddress(GetModuleHandleA("vital.dll"), "stSetPause");
    o_gmsgout = (fn_msgout)*slot;
    VirtualProtect(slot, 4, PAGE_READWRITE, &old); *slot = (void *)my_game_msgout; VirtualProtect(slot, 4, old, &old);
    logf("host: intro 'back to menu' filter on (stSetPause %p)", (void *)g_stpause);
}

static void hook_streaming(HMODULE game);

/* ---- host bandwidth: svNetworkSndFrame gives each client a per-frame byte budget
 *   rate(machine+0x54) * dt  -  netGetRcvSpeed(machine) * dt     (debt at machine+0x50)
 * and skips every queued entity while the budget is < 0 (vital 0x55040A69). The guest uploads its player
 * ~120x/s, more than its default rate, so the budget was always negative: the host's 300 entities (its
 * player, NPCs, cars) stayed queued (sv_bits 05) and never reached the guest. Raise the rate. ---- */
static int g_host_rate = 400000;
static void host_rate_boost(void)
{
    int c; static int logged;
    /* 0.15.5: c = 0 too = machine 1, the host's OWN client. After a host New Game its rate was 0 as well,
     * so the host's server never sent the world to the host's client (cl_ent nearly empty, no player to
     * view) and Xenus drew the main menu instead of the world. Loading a save set the rate, so it worked. */
    for (c = 0; c < 31; c++) {
        BYTE *m = V.machine + (c + 1) * 0xd8c;
        if (*(int *)(m + 4) != 2) continue;
        if (*(int *)(m + 0x54) < g_host_rate) {
            if (logged++ < 4) logf("host: machine %d send rate %d -> %d bytes/s (debt %d)", c + 1, *(int *)(m + 0x54), g_host_rate, *(int *)(m + 0x50));
            *(int *)(m + 0x54) = g_host_rate;
        }
    }
}

static int g_send_filter_on = 1;
static void world_sync_tick(void);
/* 0.16.15: frame limiter (ini fps_limit, 0 = off). The engine has none: in fullscreen it draws as many frames
 * as it can, one CPU core at 100%. client_send_frame runs once per frame on host and guest; this waits there
 * until 1/fps_limit s have passed since the last frame (1 ms timer resolution, short spin for the rest). */
#pragma comment(lib, "winmm.lib")
static int g_gpuwait_n;
static void fps_limit_tick(void)
{
    static int lim = -1, logs, frames; static LARGE_INTEGER f, last, t0; static DWORD lastlog;
    LARGE_INTEGER now; double want, el;
    if (lim < 0) {
        lim = GetPrivateProfileIntA("coop", "fps_limit", 120, g_ini);
        if (lim > 0 && lim < 20) lim = 20;
        QueryPerformanceFrequency(&f); QueryPerformanceCounter(&last); t0 = last; lastlog = GetTickCount();
        if (lim > 0) timeBeginPeriod(1);
        logf("0.16.15: frame limiter %d fps%s", lim, lim > 0 ? "" : " (off)");
    }
    frames++;
    if (GetTickCount() - lastlog > 30000 && logs < 6) {     /* how fast frames really come, for checking */
        QueryPerformanceCounter(&now);
        logf("frame rate: %.0f fps over the last %.0f s (limit %d), GPU waits slept %d ms", frames / ((double)(now.QuadPart - t0.QuadPart) / f.QuadPart),
             (double)(now.QuadPart - t0.QuadPart) / f.QuadPart, lim, g_gpuwait_n);
        g_gpuwait_n = 0;
        t0 = now; frames = 0; lastlog = GetTickCount(); logs++;
    }
    if (lim <= 0) return;
    want = 1.0 / lim;
    for (;;) {
        QueryPerformanceCounter(&now);
        el = (double)(now.QuadPart - last.QuadPart) / f.QuadPart;
        if (el >= want) break;
        if (want - el > 0.0015) Sleep(1); else Sleep(0);
    }
    if (el > want * 4) last = now;                     /* a long frame (loading): do not try to catch up */
    else last.QuadPart += (LONGLONG)(want * f.QuadPart);
}
/* 0.16.16: the limiter in client_send_frame only ran in the world (stMode 3/4); the main menu and loading
 * screens still ran one core flat out. VITALENGINE::MessageLoop (verender2) is the engine's main loop: it
 * drains window messages with PeekMessageA, then draws one frame. The PeekMessageA that finds no more
 * messages, called from that loop, marks one frame on every screen; the limiter waits there. */
/* 0.16.16: the real CPU burner. dx8render.dll (+0x7EE4) waits for the graphics card every frame with
 * "while (query->GetData(&x, 4, FLUSH) == S_FALSE) ;" - a tight loop with no pause, so one core sat at 100%
 * whenever the card was behind (vsync / fullscreen). "call [ecx+1Ch]; cmp eax,ebx; je loop" (7 bytes at
 * +0x7EF6) becomes a call to gpu_wait: the same GetData, with Sleep(1) between tries (1 ms timer). */
static int g_gpuwait_on; static void (WINAPI *g_psleep)(DWORD) = Sleep;
__declspec(naked) static void gpu_wait(void)
{
    __asm {
    again:
        push dword ptr [esp + 10h]
        push dword ptr [esp + 10h]
        push dword ptr [esp + 10h]
        push dword ptr [esp + 10h]
        mov ecx, dword ptr [esp]
        mov ecx, dword ptr [ecx]
        call dword ptr [ecx + 1Ch]
        cmp eax, 1
        jne done
        inc g_gpuwait_n
        push 1
        call dword ptr [g_psleep]
        jmp again
    done:
        ret 10h
    }
}
/* 0.16.18: dx8render's 2D triangle drawer (TPrimitiveFactory::DrawIndexedTriangles_2D, +0x9080) reads the
 * material table (+0xB7FF0) without checking it. While a level loads the table is briefly gone, and a window
 * message that redraws the menu then crashed the game (crash.txt: DrawIndexedTriangles_2D+0x140 from DrawBox /
 * DrawMenu). The function now returns at once while the table is missing (it draws nothing either way). */
static BYTE *g_dx_mat, *g_dx_tri_back; static int g_dx_tri_skips;
__declspec(naked) static void dx_tri_guard(void)
{
    __asm {
        mov eax, g_dx_mat
        cmp dword ptr [eax], 0
        je skip
        sub esp, 3Ch
        push ebx
        push ebp
        jmp dword ptr [g_dx_tri_back]
    skip:
        inc g_dx_tri_skips
        ret 14h
    }
}
/* 0.16.19: dx8render's frame pacing (TLagLimiter::LimitLag, +0x7E70) issues and polls GPU queries kept in a
 * small ring; after a device reset during loading a slot can be empty and the game crashed reading it
 * (crash.txt: LimitLag+0x55 at +0x7EA7, ECX=0). Both reads ("mov eax,[ebp+eax*4]; mov ecx,[eax]" at +0x7EA3
 * and +0x7EE7) now skip an empty slot: the issue is skipped, the wait loop ends. */
static BYTE *g_ll_back1, *g_ll_skip1, *g_ll_back2, *g_ll_skip2; static int g_ll_skips;
__declspec(naked) static void ll_guard1(void)
{
    __asm {
        mov eax, dword ptr [ebp + eax*4]
        test eax, eax
        jz empty
        mov ecx, dword ptr [eax]
        jmp dword ptr [g_ll_back1]
    empty:
        inc g_ll_skips
        jmp dword ptr [g_ll_skip1]
    }
}
__declspec(naked) static void ll_guard2(void)
{
    __asm {
        mov eax, dword ptr [ebp + eax*4]
        test eax, eax
        jz empty
        mov ecx, dword ptr [eax]
        jmp dword ptr [g_ll_back2]
    empty:
        inc g_ll_skips
        jmp dword ptr [g_ll_skip2]
    }
}
static void hook_lag_limiter(BYTE *d)
{
    static const BYTE want[] = { 0x8B, 0x44, 0x85, 0x00, 0x8B, 0x08 }; BYTE *a1 = d + 0x7EA3, *a2 = d + 0x7EE7; DWORD old; int k;
    if (memcmp(a1, want, 6) || memcmp(a2, want, 6) || a1[6] != 0x53 || a2[6] != 0x53) { logf("0.16.19: frame pacing guard: bytes differ, not patched"); return; }
    g_ll_back1 = a1 + 6; g_ll_skip1 = d + 0x7EB5; g_ll_back2 = a2 + 6; g_ll_skip2 = d + 0x7EFD;
    for (k = 0; k < 2; k++) {
        BYTE *a = k ? a2 : a1; void *to = k ? (void *)ll_guard2 : (void *)ll_guard1;
        VirtualProtect(a, 6, PAGE_EXECUTE_READWRITE, &old);
        a[0] = 0xE9; *(int *)(a + 1) = (int)((BYTE *)to - (a + 5)); a[5] = 0x90;
        VirtualProtect(a, 6, old, &old); FlushInstructionCache(GetCurrentProcess(), a, 6);
    }
    logf("0.16.19: frame pacing guard on (dx8render +0x7EA3/+0x7EE7 skip an empty GPU query slot)");
}
/* 0.16.19: a crash that the game's own crash.txt writer never saw (Salty's log just stopped). The last
 * vectored handler logs every access violation / stack overflow with module+offset and the return addresses
 * found on the stack (first chance: one our own __try then handles is logged too, marked as such later). */
static void mod_of(void *a, char *out)
{
    MEMORY_BASIC_INFORMATION mi; char path[MAX_PATH], *n;
    out[0] = 0;
    if (!VirtualQuery(a, &mi, sizeof mi) || !mi.AllocationBase || !GetModuleFileNameA((HMODULE)mi.AllocationBase, path, sizeof path)) { sprintf(out, "%p", a); return; }
    n = strrchr(path, '\\'); sprintf(out, "%s+%X", n ? n + 1 : path, (unsigned)((BYTE *)a - (BYTE *)mi.AllocationBase));
}
static LONG WINAPI crash_veh(EXCEPTION_POINTERS *x)
{
    static volatile LONG n; DWORD c = x->ExceptionRecord->ExceptionCode; char m[96], st[600]; DWORD *sp; int k, got = 0;
    if (c < 0xC0000000 || c == 0xE06D7363) return EXCEPTION_CONTINUE_SEARCH;   /* 0.16.21: every error-class code */
    if (InterlockedIncrement(&n) > 25) return EXCEPTION_CONTINUE_SEARCH;
    mod_of(x->ExceptionRecord->ExceptionAddress, m); st[0] = 0;
    if (c != EXCEPTION_STACK_OVERFLOW) {
        sp = (DWORD *)(INT_PTR)x->ContextRecord->Esp;
        for (k = 0; k < 400 && got < 10 && !IsBadReadPtr(sp + k, 4); k++) {
            MEMORY_BASIC_INFORMATION mi; DWORD v = sp[k];
            if (v < 0x10000 || !VirtualQuery((void *)(INT_PTR)v, &mi, sizeof mi) || !(mi.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE | PAGE_EXECUTE_READWRITE)) || mi.Type != MEM_IMAGE) continue;
            { char r[96]; mod_of((void *)(INT_PTR)v, r); if (strlen(st) + strlen(r) < sizeof st - 2) { strcat(st, " "); strcat(st, r); got++; } }
        }
    }
    logf("EXCEPTION %08X at %s (thread %lu, %s %p, ecx %08lX eax %08lX) stack:%s", c, m, GetCurrentThreadId(),
         x->ExceptionRecord->NumberParameters > 1 ? (x->ExceptionRecord->ExceptionInformation[0] ? "write" : "read") : "-",
         x->ExceptionRecord->NumberParameters > 1 ? (void *)x->ExceptionRecord->ExceptionInformation[1] : NULL,
         x->ContextRecord->Ecx, x->ContextRecord->Eax, st);
    return EXCEPTION_CONTINUE_SEARCH;
}
static void hook_dx_tri(BYTE *d)
{
    static const BYTE want[] = { 0x83, 0xEC, 0x3C, 0x53, 0x55, 0x56, 0x8B, 0x74, 0x24, 0x5C };
    BYTE *at = d + 0x9080; DWORD old;
    if (memcmp(at, want, sizeof want) || memcmp(d + 0x909D, "\x8B\x0D", 2) || *(BYTE **)(d + 0x909F) != d + 0xB7FF0) { logf("0.16.18: menu draw guard: bytes differ, not patched"); return; }
    g_dx_mat = d + 0xB7FF0; g_dx_tri_back = at + 5;
    VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &old);
    at[0] = 0xE9; *(int *)(at + 1) = (int)((BYTE *)dx_tri_guard - (at + 5));
    VirtualProtect(at, 5, old, &old); FlushInstructionCache(GetCurrentProcess(), at, 5);
    logf("0.16.18: menu draw guard on (dx8render +0x9080 skips drawing while the material table is missing)");
}
static void hook_gpu_wait(void)
{
    static const BYTE want[] = { 0xFF, 0x51, 0x1C, 0x3B, 0xC3, 0x74, 0xE7 };
    static int tried; BYTE *d = (BYTE *)GetModuleHandleA("DX8RENDER.DLL"), *at; DWORD old;
    if (g_gpuwait_on || !d || tried) return;
    tried = 1;
    if (GetPrivateProfileIntA("coop", "guard_menu_draw", 1, g_ini)) { hook_dx_tri(d); hook_lag_limiter(d); }
    if (GetPrivateProfileIntA("coop", "log_exceptions", 1, g_ini)) { AddVectoredExceptionHandler(0, crash_veh); logf("0.16.19: exceptions are logged"); }
    if (!GetPrivateProfileIntA("coop", "gpu_wait_sleep", 1, g_ini)) { logf("0.16.16: GPU wait fix off (gpu_wait_sleep=0)"); return; }
    at = d + 0x7EF6;
    if (memcmp(at, want, sizeof want)) { logf("0.16.16: GPU wait loop bytes differ, not patched"); return; }
    timeBeginPeriod(1);
    VirtualProtect(at, 7, PAGE_EXECUTE_READWRITE, &old);
    at[0] = 0xE8; *(int *)(at + 1) = (int)((BYTE *)gpu_wait - (at + 5)); at[5] = 0x90; at[6] = 0x90;
    VirtualProtect(at, 7, old, &old); FlushInstructionCache(GetCurrentProcess(), at, 7);
    g_gpuwait_on = 1;
    logf("0.16.16: GPU wait loop sleeps instead of spinning (dx8render +0x7EF6)");
}
typedef BOOL (WINAPI *fn_peekmsg)(LPMSG, HWND, UINT, UINT, UINT);
static fn_peekmsg o_peekmsg; static BYTE *g_ml_lo, *g_ml_hi; static int g_peek_on;
/* 0.16.18 TEST ONLY (off by default): test_autoload_slot=N loads Save\saveNN.bin by itself ~8 s after the
 * menu is up (Xenus LoadGame, the same call the Load menu makes) - for testing without anyone clicking. */
static void test_autoload(void)
{
    static int slot = -2; static DWORD t0;
    if (slot == -2) { char md[16]; slot = GetPrivateProfileIntA("coop", "test_autoload_slot", -1, g_ini); t0 = GetTickCount();
        GetPrivateProfileStringA("coop", "mode", "", md, sizeof md, g_ini); if (_stricmp(md, "host")) slot = -1; }   /* host only */
    if (slot < 0 || GetTickCount() - t0 < 25000) return;
    {   typedef void (__cdecl *fn_lgc)(const char *, const char *); static char sv[64], mp[64];
        fn_lgc lg = (fn_lgc)GetProcAddress(GetModuleHandleA(NULL), "?LoadGameChecked@@YAXPBD0@Z");
        sprintf(sv, "Save\\save%.2d.bin", slot); sprintf(mp, "Save\\map%.2d.bin", slot);
        logf("TEST: test_autoload_slot=%d - loading %s by itself", slot, sv);
        slot = -1;
        if (lg) lg(sv, mp); }
}
static BOOL WINAPI my_peekmsg(LPMSG m, HWND h, UINT a, UINT b, UINT r)
{
    BOOL x = o_peekmsg(m, h, a, b, r);
    if (!x) { BYTE *ra = (BYTE *)_ReturnAddress(); if (ra >= g_ml_lo && ra < g_ml_hi) { if (!g_gpuwait_on) hook_gpu_wait(); fps_limit_tick(); test_autoload(); } }
    return x;
}
static void hook_frame_limiter(void)
{
    HMODULE vr = GetModuleHandleA("verender2.dll"); void **slot; BYTE *ml;
    if (g_peek_on || !vr) return;
    ml = (BYTE *)GetProcAddress(vr, "?MessageLoop@VITALENGINE@@YIXXZ");
    if (!ml) {                                        /* not exported: its known place, checked by its first bytes */
        static const BYTE want[] = { 0x83, 0xEC, 0x1C, 0x33, 0xC9, 0x89, 0x0C, 0x24 };
        BYTE *c = (BYTE *)vr + 0xCB60;
        if (!memcmp(c, want, sizeof want) && *(void ***)(c + 0x31) != NULL) ml = c;
    }
    slot = find_iat(vr, "USER32.dll", "PeekMessageA");
    if (!slot) slot = find_iat(vr, "user32.dll", "PeekMessageA");
    static int failed; if (!ml || !slot) { if (failed++) return; logf("0.16.16: frame limiter hook not found (MessageLoop %p, PeekMessageA slot %p) - world only", (void *)ml, (void *)slot); return; }
    g_ml_lo = ml; g_ml_hi = ml + 0x98;
    o_peekmsg = (fn_peekmsg)patch_iat(slot, (void *)my_peekmsg);
    g_peek_on = 1;
    logf("0.16.16: frame limiter on every screen (engine message loop)");
}
static void __cdecl client_send_frame(void)
{
    if (!g_peek_on) hook_frame_limiter();
    if (!g_peek_on && vital_load() && (*V.mode == 3 || *V.mode == 4)) fps_limit_tick();
    if (vital_load() && (*V.mode == 3 || *V.mode == 4)) world_sync_tick();
    if (vital_load() && *V.mode == 3) { host_world_ready(); host_rate_boost(); o_sndframe(); return; }
    if (vital_load() && *V.mode == 4) client_world_ready();
    if (g_send_filter_on && vital_load() && *V.mode == 4) {
        int keep[4], k, p, n = 0;
        static const int slot[4] = { 10, 0, 1, 4 };
        for (k = 0; k < 4; k++) keep[k] = V.clfocus(slot[k]);
        int remote[31], c;
        /* the send loop runs once per machine (cur_wclient = column c, machine c+1). Clear every REMOTE
         * machine's column (state 2), never a local one (state 3) - the client needs its own objects. */
        /* 0.13.1: column 0 (machine 1) is the guest's own loopback to its client side. 0.10-0.13 cleared it too,
         * so nothing the guest made after joining (its weapon model, rain, ...) reached its own client side, and
         * t_wpnmodel::svChange (needs cl_ent[weapon]) refused every weapon. Only clear machines 2+ (the host). */
        for (c = 0; c < 31; c++) remote[c] = c >= 1 && *(int *)(V.machine + (c + 1) * 0xd8c + 4) == 2;
        for (p = 1; p < 4096; p++) {
            int any = 0;
            if (!V.sv_ent[p]) continue;
            if (p == keep[0] || p == keep[1] || p == keep[2] || p == keep[3]) continue;
            /* 0.14.3: always send our OWN character. When the host creates it with msg 0x73 the focus is not on it
             * yet in its first frame, the filter ate its "create" bit and the host never saw the guest. */
            if (*(DWORD *)((BYTE *)V.sv_ent[p] + 8) == 0x706c6179 && *(int *)((BYTE *)V.sv_ent[p] + 0x1a4) == 0) continue;
            for (c = 0; c < 31; c++) if (remote[c] && V.sv_bits[p * 31 + c]) { V.sv_bits[p * 31 + c] = 0; any = 1; }
            n += any;
        }
        if (n && g_snd_cleared_log < 5) {
            g_snd_cleared_log++;
            logf("client send filter: kept only pids %d/%d/%d/%d, held back %d local entities; machine states m0..m4 = %d %d %d %d %d",
                 keep[0], keep[1], keep[2], keep[3], n,
                 *(int *)(V.machine + 4), *(int *)(V.machine + 0xd8c + 4), *(int *)(V.machine + 2 * 0xd8c + 4),
                 *(int *)(V.machine + 3 * 0xd8c + 4), *(int *)(V.machine + 4 * 0xd8c + 4));
        }
    }
    o_sndframe();
}

static void hook_client_send(void)
{
    BYTE *v = (BYTE *)GetModuleHandleA("vital.dll"), *p; DWORD old;
    if (!v) return;
    p = v + SND_CALL;
    if (p[0] != 0xE8 || p + 5 + *(int *)(p + 1) != v + SND_FUNC) { logf("client send filter: bytes differ, not installed"); return; }
    o_sndframe = (fn_void)(v + SND_FUNC);
    VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old);
    *(int *)(p + 1) = (int)((BYTE *)client_send_frame - (p + 5));
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    logf("client send filter on (only the guest's own player/vehicle is sent to the host)");
}

/* ---- client: Xenus LoadGameChecked (export, +0x4EB00) runs the save-load sequence (Ordinal_611(3) ...
 * lsmLoadFile ... Ordinal_11/Ordinal_611(4)). With lsmLoadFile skipped on the client that left it on the
 * LOADING screen forever. New Game (NewGameChecked, +0x4E7E0) got in-game on the client before, so on the
 * client Load Game jumps straight to New Game. Both are cdecl, the caller pops the 2 args. ---- */
static BYTE *g_newgame_checked; static char g_guest_slot_pending[MAX_PATH];
static void __cdecl guest_loadgame(const char *a, const char *b)
{
    const char *f = (a && strstr(a, "map")) ? b : a;     /* one argument is the slot's map picture file */
    if (f && !IsBadStringPtrA(f, MAX_PATH)) { strncpy(g_guest_slot_pending, f, MAX_PATH - 1); }
    logf("client: Load Game of '%s' -> joining the host (character from that slot)", g_guest_slot_pending);
    ((void (__cdecl *)(void))g_newgame_checked)();
}
static void hook_loadgame_to_newgame(void)
{
    BYTE *x = (BYTE *)GetModuleHandleA(NULL), *lg, *ng; DWORD old;
    lg = (BYTE *)GetProcAddress((HMODULE)x, "?LoadGameChecked@@YAXPBD0@Z");
    ng = (BYTE *)GetProcAddress((HMODULE)x, "?NewGameChecked@@YAXXZ");
    if (!lg) lg = x + 0x4EB00;
    if (!ng) ng = x + 0x4E7E0;
    if (lg != x + 0x4EB00 || ng != x + 0x4E7E0) logf("note: LoadGameChecked %p NewGameChecked %p (base %p)", lg, ng, x);
    g_newgame_checked = ng;
    VirtualProtect(lg, 5, PAGE_EXECUTE_READWRITE, &old);
    lg[0] = 0xE9; *(int *)(lg + 1) = (int)((BYTE *)guest_loadgame - (lg + 5));
    VirtualProtect(lg, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), lg, 5);
    logf("client: Load Game now runs New Game (the world comes from the host)");
}

static void hook_map_npcs(HMODULE game);
static void hook_traffic_global(BYTE *g); static void hook_car_driver_guard(BYTE *g);
static void install_hooks(void)
{
    static int bind_done, lsm_done;
    if (!lsm_done && (!_stricmp(g_mode, "host") || !_stricmp(g_mode, "join"))) {
        void **slot = find_iat(GetModuleHandleA(NULL), "vital.dll", "?lsmLoadFile@@YAHPAD@Z");
        if (slot) { o_lsmload = (fn_lsmload)patch_iat(slot, (void *)hook_lsmload); logf("hooked lsmLoadFile in Xenus.exe"); }
        else logf("lsmLoadFile import not found in Xenus.exe");
        if (!_stricmp(g_mode, "join") && GetPrivateProfileIntA("coop", "client_load_as_new", 1, g_ini))
            hook_loadgame_to_newgame();
        lsm_done = 1;
    }
    if (g_two) hook_createfile_all();
    if (!bind_done && !_stricmp(g_mode, "join")) {
        void **slot = find_iat_ord(GetModuleHandleA("vital.dll"), "WSOCK32.dll", 2);
        if (slot) {
            g_client_port = GetPrivateProfileIntA("coop", "client_port", 15012, g_ini);
            o_bind = (fn_bind)patch_iat(slot, (void *)hook_bind);
            logf("hooked bind in vital.dll");
        } else logf("bind import not found in vital.dll");
        bind_done = 1;
    }
    if (!g_hooked_cmd) {
        HMODULE game = GetModuleHandleA("game.dll");
        void **slot = find_iat(game, "vital.dll", "?stGetCmdLine@@YAXPAD@Z");
        void **slot2 = find_iat(game, "vital.dll", "?stStartGame@@YAHXZ");
        if (slot && slot2) {
            o_getcmd = (fn_getcmd)patch_iat(slot, (void *)hook_getcmd);
            o_startgame = (fn_startgame)patch_iat(slot2, (void *)hook_startgame);
            g_hooked_cmd = 1;
            logf("hooked stGetCmdLine and stStartGame in game.dll");
            if (GetPrivateProfileIntA("coop", "stream_all_players", 1, g_ini)) hook_streaming(game);
            if (!_stricmp(g_mode, "host")) {
                hook_attach_install();
                g_host_rate = GetPrivateProfileIntA("coop", "host_send_rate", 400000, g_ini);
                if (g_host_rate > 0) hook_client_send();   /* same svNewFrame hook; host path raises send rates */
            }
            if (!_stricmp(g_mode, "join") && GetPrivateProfileIntA("coop", "client_block_creates", 0, g_ini))
                hook_client_creates(game);
            if ((!_stricmp(g_mode, "join") && GetPrivateProfileIntA("coop", "client_skip_map_npcs", 1, g_ini)) ||
                (!_stricmp(g_mode, "host") && GetPrivateProfileIntA("coop", "spawn_menu", 1, g_ini)))
                hook_map_npcs(game);   /* 0.16.18: also records spawn templates (host and guest) */
            if (!_stricmp(g_mode, "host")) hook_traffic_global((BYTE *)game);   /* 0.16.21 */
            hook_car_driver_guard((BYTE *)game);                                 /* 0.16.23, both sides */
            if (!_stricmp(g_mode, "join")) {
                g_send_filter_on = GetPrivateProfileIntA("coop", "client_send_filter", 1, g_ini);
                g_world_ready_on = GetPrivateProfileIntA("coop", "client_world_ready", 1, g_ini);
                hook_client_send();
            }
        } else {
            logf("game.dll %p: stGetCmdLine import not found yet", (void *)game);
        }
    }
    if (g_two && !g_hooked_mutex) {
        void **slot = find_iat(GetModuleHandleA(NULL), "kernel32.dll", "CreateMutexA");
        if (slot) {
            o_mutex = (fn_mutex)patch_iat(slot, (void *)hook_mutex);
            g_hooked_mutex = 1;
            logf("hooked CreateMutexA in Xenus.exe");
        } else {
            logf("CreateMutexA import not found in Xenus.exe");
        }
    }
}

/* ---- engine console capture: ConPrintf / DebugPrintf in vital.dll are redirected into our log ---- */
static void __cdecl my_conprintf(char *fmt, ...)
{
    char b[1024]; va_list ap; size_t n;
    va_start(ap, fmt); _vsnprintf(b, sizeof b - 1, fmt, ap); va_end(ap); b[sizeof b - 1] = 0;
    n = strlen(b); while (n && (b[n - 1] == '\n' || b[n - 1] == '\r')) b[--n] = 0;
    logf("con: %s", b);
}

static void jmp_hook(void *at, void *to)
{
    DWORD old; BYTE *p = (BYTE *)at;
    if (!p) return;
    VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old);
    p[0] = 0xE9; *(DWORD *)(p + 1) = (DWORD)((BYTE *)to - (p + 5));
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
}

static void hook_console(void)
{
    HMODULE v = GetModuleHandleA("vital.dll");
    if (!v) { logf("console capture: vital.dll not loaded"); return; }
    jmp_hook(GetProcAddress(v, "?ConPrintf@@YAXPADZZ"), (void *)my_conprintf);
    jmp_hook(GetProcAddress(v, "?DebugPrintf@@YAXPADZZ"), (void *)my_conprintf);
    logf("console capture on");
}

/* ---- net guard: inside clNetworkFrame (vital 0x5503b6a0), right after an entity message's 3 flag bits
 * are read. A pid outside cl_ent[4096], or an update for an entity we do not have, means the bit stream
 * lost sync (an earlier message read a different number of bits than the server wrote). We log the
 * messages of that packet and skip the rest of it instead of crashing. ---- */
#define NG_SITE  0x3B962   /* add esp,0xc ; cmp byte [esp+0xf],5 */
#define NG_CONT  0x3B96A
#define NG_DROP  0x3BCAC   /* receive next packet */
typedef int (__cdecl *fn_bplen)(void *);
static DWORD g_ng_cont, g_ng_drop;
static void ***g_cl_ent;
static fn_bplen g_bplen;
static struct { int pid, flags, bit; DWORD type; } g_ng[64];
static int g_ng_n, g_ng_last, g_ng_drops, g_ng_msgs;

static DWORD ent_type(int pid)
{
    void **e = (pid >= 0 && pid < 4096) ? g_cl_ent[pid] : NULL;
    return (e && !IsBadReadPtr(e, 12)) ? *(DWORD *)((BYTE *)e + 8) : 0;
}

static int ent_owner(int pid)   /* machine that created a network entity (t_entity +0x1a4), -1 if none */
{
    void **e = (pid >= 0 && pid < 4096) ? g_cl_ent[pid] : NULL;
    return (e && !IsBadReadPtr((BYTE *)e + 0x1a4, 4)) ? *(int *)((BYTE *)e + 0x1a4) : -1;
}

static int *g_stmode;

static int is_play(void *e) { return e && !IsBadReadPtr(e, 12) && *(DWORD *)((BYTE *)e + 8) == 0x706c6179; }

/* host, main thread, every 2 s: if a guest's character exists under a different pid than the one the
 * server gave it (player table +0x100), point that guest's camera/controls at the real one. */
static void guest_focus_fix(void)
{
    static DWORD last; DWORD now = GetTickCount(); int m, p;
    if (now - last < 2000) return;
    last = now;
    if (!vital_load() || *V.mode != 3) return;
    for (m = 2; m < 31; m++) {
        short *ip; int cur, found = 0;
        if (*(int *)(V.machine + m * 0xd8c + 4) != 2) continue;
        ip = (short *)(player_info(m) + 0x100); cur = *ip;
        if (cur > 0 && cur < 4096 && (is_play(g_cl_ent[cur]) || is_play(V.sv_ent[cur]))) continue;
        for (p = 1; p < 4096 && !found; p++)
            if (is_play(g_cl_ent[p]) && ent_owner(p) == m) found = p;
        if (!found) continue;
        logf("guest focus fix: %s (machine %d) has pid %d, server had %d; re-pointing camera and controls",
             (char *)player_info(m) + 1, m, found, cur);
        *ip = (short)found;
        V.svfocus((unsigned short)m, 4, found); V.svfocus((unsigned short)m, 1, found);
        V.svfocus((unsigned short)m, 0, found); V.svfocus((unsigned short)m, 10, found);
    }
}

static int __cdecl net_check(BYTE *pkt, int pid, int flags, int from)
{
    int bit = g_bplen(pkt + 0x408), end = g_bplen(pkt + 0x414), bad, i, foreign = 0;
    if (g_stmode && *g_stmode == 3) guest_focus_fix();
    if (g_bring_guests && InterlockedExchange(&g_bring_guests, 0)) { if (g_inited15 && g_admin_on) admin_push("bring all"); else bring_guests(); }   /* F8 on the host */
    if (bit < g_ng_last) g_ng_n = 0;             /* new packet */
    g_ng_last = bit;
    if (g_ng_n < 64) { g_ng[g_ng_n].pid = pid; g_ng[g_ng_n].flags = flags; g_ng[g_ng_n].bit = bit; g_ng[g_ng_n].type = ent_type(pid); g_ng_n++; }
    g_ng_msgs++;
    if (g_stmode && *g_stmode == 4) {   /* client diagnostics: what the server sends us */
        static int creates, logged, upd, per_from[32]; static DWORD last;
        DWORD now = GetTickCount();
        if (from >= 0 && from < 32) per_from[from]++;
        if (flags & 1) {
            creates++;
            if (logged++ < 40) {
                DWORD t = pid < 4096 && g_cl_ent[pid] ? ent_type(pid) : 0;
                logf("client: create from machine %d for pid %d (slot %s %.4s)", from, pid, t ? "TAKEN by" : "free", t ? (char *)&t : "");
            }
        } else if (flags & 4) upd++;
        if (now - last > 5000) {
            last = now;
            logf("client: entity msgs so far: creates %d, updates %d, from m0 %d m1 %d m2 %d m3 %d", creates, upd,
                 per_from[0], per_from[1], per_from[2], per_from[3]);
        }
    }
    bad = pid >= 4096 || (!(flags & 1) && (flags & 4) && !g_cl_ent[pid]);
    /* host: a guest (machine >= 2) may only update entities it created itself. Its other entity numbers
     * come from its own world and mean different things here (e.g. pid 101 = the host's player);
     * reading them with the wrong layout desyncs the packet. An update has no length, so the rest of
     * the packet has to be skipped. */
    if (!bad && g_stmode && *g_stmode == 3 && from >= 2 && from < 31 && (flags & 4) && g_cl_ent[pid] &&
        ent_owner(pid) != from) { bad = 1; foreign = 1; }
    if (!bad) return 0;
    g_ng_drops++;
    if (g_ng_drops <= 30) {
        char line[4096], one[80]; DWORD t;
        sprintf(line, "netguard: drop #%d (msgs so far %d) from machine %d, pid=%d flags=%d owner=%d at bit %d/%d%s. packet:",
                g_ng_drops, g_ng_msgs, from, pid, flags, pid < 4096 ? ent_owner(pid) : -1, bit, end,
                foreign ? " (guest updated an entity it does not own)" : "");
        for (i = 0; i < g_ng_n && strlen(line) < sizeof line - 80; i++) {
            t = g_ng[i].type;
            sprintf(one, " [%d f%d @%d %.4s o%d]", g_ng[i].pid, g_ng[i].flags, g_ng[i].bit, t ? (char *)&t : "----",
                    ent_owner(g_ng[i].pid));
            strcat(line, one);
        }
        logf("%s", line);
    } else if (g_ng_drops % 100 == 0) logf("netguard: %d drops", g_ng_drops);
    g_ng_n = 0; g_ng_last = 0;
    return 1;
}

__declspec(naked) static void net_stub(void)
{
    __asm {
        add esp, 0x0c
        pushad
        pushfd
        movzx eax, byte ptr [esp + 36 + 0x0f]
        mov ecx, dword ptr [esp + 36 + 0x14]
        push ecx
        push eax
        push ebx
        lea eax, [esp + 12 + 36 + 0x20]
        push eax
        call net_check
        add esp, 16
        test eax, eax
        jnz drop
        popfd
        popad
        cmp byte ptr [esp + 0x0f], 5
        jmp dword ptr [g_ng_cont]
    drop:
        popfd
        popad
        jmp dword ptr [g_ng_drop]
    }
}

static void hook_netguard(void)
{
    static const BYTE want[] = { 0x83,0xC4,0x0C,0x80,0x7C,0x24,0x0F,0x05 };
    BYTE *v = (BYTE *)GetModuleHandleA("vital.dll"), *p; DWORD old;
    if (!v) { logf("netguard: vital.dll not loaded"); return; }
    p = v + NG_SITE;
    if (memcmp(p, want, sizeof want)) { logf("netguard: bytes differ, not installed"); return; }
    g_cl_ent = (void ***)GetProcAddress((HMODULE)v, "?cl_ent@@3PAPAVt_entity@@A");
    g_bplen = (fn_bplen)GetProcAddress((HMODULE)v, "?bpGetLen@@YAHPAUt_bitptr@@@Z");
    g_stmode = (int *)GetProcAddress((HMODULE)v, "?stMode@@3HA");
    if (!g_cl_ent || !g_bplen) { logf("netguard: exports missing"); return; }
    g_ng_cont = (DWORD)(v + NG_CONT); g_ng_drop = (DWORD)(v + NG_DROP);
    jmp_hook(p, (void *)net_stub);
    VirtualProtect(p + 5, 3, PAGE_EXECUTE_READWRITE, &old); memset(p + 5, 0x90, 3); VirtualProtect(p + 5, 3, old, &old);
    logf("netguard on");
}

/* ==== 0.13 world sync ====================================================================================
 * 1) game clock: game.dll keeps the time of day in four floats (gtimeLoad order): +0x7F5728 elapsed (x10 =
 *    game seconds), +0x19102C, +0x191028, +0x191030 (start time). Xenus DrawSky picks sky/rain from the time and
 *    the player's area, so copying the host's clock to the guest also lines up day/night and weather.
 *    The clock goes over a small side channel (UDP sync_port, default 15013): the guest says hello every
 *    second, the host answers each guest twice a second.
 * 2) duplicates: the guest loads the map itself (local pids), and the host's NPCs/cars arrive as well, so the
 *    guest saw everything twice. The guest removes its own networked copies of the types the host sends.
 * 3) weapon in hand: t_player::CreateWeapon (game +0x6C430) makes the 'wpnm' entity (local pid, never sent).
 *    The host only learns the guest's weapon through the guest player's net table, so a guest player without
 *    its own wpnm on the host shows no gun. The host creates one for it. Logged to see what each side has. */
#pragma comment(lib, "ws2_32.lib")
#define GT_ELAPSED 0x7F5728
#define GT_A       0x19102C
#define GT_B       0x191028
#define GT_START   0x191030
#define SYNC_MAGIC 0x31535042   /* "BPS1" */
#pragma pack(push, 1)
struct sync_pkt { DWORD magic, kind, seq; DWORD gt[4]; DWORD wx[6]; };
#pragma pack(pop)
/* Xenus DrawSky rolls the weather with rand() once per game hour, so a shared clock is not enough:
 * +0x25941B4 current sky, +0x25941B8 next, +0x25941C8 hour already rolled, +0x25941B0 (word) counter,
 * +0x25941BC/CC/CD/CE flags (CC = raining; game.dll rainNewFrame reads it through pipeline 0x807F). */
#define XW_BASE 0x25941B0
static SOCKET g_sync = INVALID_SOCKET;
static int g_sync_weather = 1, g_click_map = 1;
static volatile int g_dead_report_pid;   /* host: a guest reported this player pid dead */
static int g_sync_on = -1, g_sync_port = 15013, g_dedupe_on = 1, g_dedupe_veh = 0, g_weapon_fix = 1;
static struct sockaddr_in g_sync_host, g_guest_addr[8];
static DWORD g_guest_seen[8];
typedef void (__fastcall *fn_this0)(void *self, void *edx);
typedef void (__cdecl *fn_enremove)(void *e);
static fn_this0 g_createweapon;
static fn_enremove g_enremove;

static void sync_open(int host)
{
    WSADATA wd; struct sockaddr_in a; u_long nb = 1;
    if (WSAStartup(MAKEWORD(2, 2), &wd)) { logf("sync: WSAStartup failed"); g_sync_on = 0; return; }
    g_sync = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_sync == INVALID_SOCKET) { logf("sync: socket failed %d", WSAGetLastError()); g_sync_on = 0; return; }
    memset(&a, 0, sizeof a); a.sin_family = AF_INET;
    a.sin_port = htons((u_short)(host ? g_sync_port : 0));
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(g_sync, (struct sockaddr *)&a, sizeof a)) { logf("sync: bind port %d failed %d", host ? g_sync_port : 0, WSAGetLastError()); closesocket(g_sync); g_sync = INVALID_SOCKET; g_sync_on = 0; return; }
    ioctlsocket(g_sync, FIONBIO, &nb);
    if (!host) {
        memset(&g_sync_host, 0, sizeof g_sync_host); g_sync_host.sin_family = AF_INET;
        g_sync_host.sin_port = htons((u_short)g_sync_port);
        g_sync_host.sin_addr.s_addr = inet_addr(g_ip[0] ? g_ip : "127.0.0.1");
    }
    logf("sync: side channel open (%s, UDP %d)", host ? "host listens" : "guest talks to host", g_sync_port);
}

static void ext_recv(int host, BYTE *b, int n);
static void dead_guest_rx(BYTE *b, int n);
static void host_hold_rx(BYTE *b, int n);
static void guest_apos_rx(BYTE *b, int n);
static void guest_vpos_rx(BYTE *b, int n);
static void tmoney_rx(int host, BYTE *b, int n);
static void pinv_rx(int host, BYTE *b, int n);
static void reward_rx(int host, BYTE *b, int n);
static void carx_rx(int host, BYTE *b, int n); static void spawn_rx(BYTE *b, int n);
static void host_ncar_rx(BYTE *b, int n); static void guest_ncar_rx(BYTE *b, int n); static void host_carin_rx(BYTE *b, int n);
static void host_carin_tick(void); static void guest_drive_tick(void); static void install_ncar_guest(BYTE *g);
static void host_sleep_rx(BYTE *b, int n);
static void sync_host_tick(BYTE *g)
{
    static DWORD last, seq; struct sync_pkt pk; struct sockaddr_in from; int fl = sizeof from, n, i;
    DWORD now = GetTickCount();
    static BYTE rb[1600];
    while ((n = recvfrom(g_sync, (char *)rb, sizeof rb, 0, (struct sockaddr *)&from, &fl)) >= 12) {
        fl = sizeof from;
        if (((struct sync_pkt *)rb)->kind >= 4) { ext_recv(1, rb, n); continue; }
        memset(&pk, 0, sizeof pk); memcpy(&pk, rb, n < (int)sizeof pk ? n : (int)sizeof pk);
        if (pk.magic == SYNC_MAGIC && pk.kind == 3) {
            if (g_dead_report_pid != (int)pk.seq) logf("sync: guest says its player %lu died", pk.seq);
            g_dead_report_pid = (int)pk.seq;
            continue;
        }
        if (pk.magic != SYNC_MAGIC || pk.kind != 1) continue;
        for (i = 0; i < 8; i++) if (g_guest_seen[i] && g_guest_addr[i].sin_addr.s_addr == from.sin_addr.s_addr && g_guest_addr[i].sin_port == from.sin_port) break;
        if (i == 8) {
            for (i = 0; i < 8; i++) if (!g_guest_seen[i] || now - g_guest_seen[i] > 15000) break;
            if (i == 8) continue;
            g_guest_addr[i] = from;
            logf("sync: guest %s:%d joined the side channel", inet_ntoa(from.sin_addr), ntohs(from.sin_port));
        }
        g_guest_seen[i] = now;
    }
    if (now - last < 500) return;
    last = now;
    pk.magic = SYNC_MAGIC; pk.kind = 2; pk.seq = ++seq;
    pk.gt[0] = *(DWORD *)(g + GT_ELAPSED); pk.gt[1] = *(DWORD *)(g + GT_A);
    pk.gt[2] = *(DWORD *)(g + GT_B);       pk.gt[3] = *(DWORD *)(g + GT_START);
    {   BYTE *x = (BYTE *)GetModuleHandleA(NULL) + XW_BASE;
        pk.wx[0] = *(DWORD *)(x + 0x00); pk.wx[1] = *(DWORD *)(x + 0x04); pk.wx[2] = *(DWORD *)(x + 0x08);
        pk.wx[3] = *(DWORD *)(x + 0x0C); pk.wx[4] = *(DWORD *)(x + 0x18); pk.wx[5] = *(DWORD *)(x + 0x1C); }
    for (i = 0; i < 8; i++)
        if (g_guest_seen[i] && now - g_guest_seen[i] < 15000)
            sendto(g_sync, (char *)&pk, sizeof pk, 0, (struct sockaddr *)&g_guest_addr[i], sizeof g_guest_addr[i]);
}

static void sync_guest_tick(BYTE *g, int ready)
{
    static DWORD last, got; struct sync_pkt pk; struct sockaddr_in from; int fl = sizeof from, n;
    DWORD now = GetTickCount();
    if (now - last >= 1000) {
        struct sync_pkt h; last = now;
        h.magic = SYNC_MAGIC; h.kind = 1; h.seq = 0; memset(h.gt, 0, sizeof h.gt);
        sendto(g_sync, (char *)&h, sizeof h, 0, (struct sockaddr *)&g_sync_host, sizeof g_sync_host);
    }
    static BYTE rb[1600];
    while ((n = recvfrom(g_sync, (char *)rb, sizeof rb, 0, (struct sockaddr *)&from, &fl)) >= 12) {
        fl = sizeof from;
        if (((struct sync_pkt *)rb)->kind >= 4) { ext_recv(0, rb, n); continue; }
        if (n < (int)sizeof pk) continue;
        memcpy(&pk, rb, sizeof pk);
        if (pk.magic != SYNC_MAGIC || pk.kind != 2 || !ready) continue;
        if (got++ % 120 == 0) {
            float he = *(float *)&pk.gt[0], hs = *(float *)&pk.gt[3], me = *(float *)(g + GT_ELAPSED), ms = *(float *)(g + GT_START);
            logf("sync: clock from host: game seconds %.0f (ours was %.0f), packet %lu", he * 10 + hs, me * 10 + ms, pk.seq);
        }
        *(DWORD *)(g + GT_ELAPSED) = pk.gt[0]; *(DWORD *)(g + GT_A) = pk.gt[1];
        *(DWORD *)(g + GT_B) = pk.gt[2];       *(DWORD *)(g + GT_START) = pk.gt[3];
        if (g_sync_weather) {
            BYTE *x = (BYTE *)GetModuleHandleA(NULL) + XW_BASE;
            static DWORD lastsky = 0xFFFFFFFF, lastrain = 0xFFFFFFFF;
            *(WORD *)(x + 0x00) = (WORD)pk.wx[0];               /* counter (word only) */
            *(DWORD *)(x + 0x04) = pk.wx[1]; *(DWORD *)(x + 0x08) = pk.wx[2];
            x[0x0C] = (BYTE)pk.wx[3];                            /* +0x25941BC flag */
            *(DWORD *)(x + 0x18) = pk.wx[4];                     /* hour already rolled */
            x[0x1C] = (BYTE)pk.wx[5]; x[0x1D] = (BYTE)(pk.wx[5] >> 8); x[0x1E] = (BYTE)(pk.wx[5] >> 16);   /* CC CD CE */
            if (pk.wx[1] != lastsky || (pk.wx[5] & 0xFF) != lastrain) {
                lastsky = pk.wx[1]; lastrain = pk.wx[5] & 0xFF;
                logf("sync: weather from host: sky %lu (next %lu), rain %lu", pk.wx[1], pk.wx[2], lastrain);
            }
        }
    }
}

typedef int (__cdecl *fn_ischild)(int, int);
static fn_ischild g_ischild; static int g_ischild_tried;
static int dedupe_type(DWORD t)
{
    /* 'andr' is a DOOR (ParseReliable 0x9E), not an android: 0.13 removed the guest's doors. Never remove them. */
    static const DWORD actors[] = { 'enpc','mhtm','robo','mdog','mcow','mjgr','mare','mlbd','body','bird','fish','bfly','parr','esnk' };
    static const DWORD vehicles[] = { 'ecar','ehel','epln','eshp','etnk','ntnk','ecrt','taxi' };
    int i;
    for (i = 0; i < (int)(sizeof actors / sizeof *actors); i++) if (t == actors[i]) return 1;
    /* 0.15.1: any other walking unit (NPC kinds not in the list above) too; 'wunt' = t_walkunit */
    if (!g_ischild_tried) { g_ischild_tried = 1; g_ischild = (fn_ischild)GetProcAddress(GetModuleHandleA("vital.dll"), "?pwIsTypeChildOf@@YAHHH@Z"); }
    if (g_ischild && t != 0x706C6179 && g_ischild((int)t, 0x77756E74)) return 1;
    if (g_dedupe_veh) for (i = 0; i < (int)(sizeof vehicles / sizeof *vehicles); i++) if (t == vehicles[i]) return 1;
    return 0;
}

static void tname(DWORD t, char *o) { o[0] = (char)(t >> 24); o[1] = (char)(t >> 16); o[2] = (char)(t >> 8); o[3] = (char)t; o[4] = 0; }

/* ---- 0.16 guest: do not create NPCs/animals/bodies from our own map data at all (the host sends its own).
 * The guest kept "removing" the same ~35 actors every 2 s (enpc 18, body 15, mhtm 2): mapCheckConditionPIDList
 * (game +0xB6DF0, every 10 s) re-creates every map object whose spawn condition (time of day, trigger,
 * dialog flag) is true and that is missing, so each removal came back a few seconds later as a NEW copy
 * the host never sent - those were the "random" unsynced NPCs. Both map creators (mapLoadObjects call at
 * +0xB6530, mapCheckConditionPIDList call at +0xB6FFC) go through stCreateEntity (game.dll import); for
 * calls from those two sites the guest now skips actor types. The host's copies arrive over the network. */
typedef void (__cdecl *fn_mapcreate)(int sm, BYTE *buf);
typedef long (__cdecl *fn_buftype2)(BYTE *);
static fn_mapcreate o_mapcreate; static fn_buftype2 g_buftype2; static BYTE *g_map_ret1, *g_map_ret2; static int *g_mapmode;
static int g_map_skipped, g_map_skip_logs; static DWORD g_map_skip_type[24]; static int g_map_skip_n[24], g_map_skip_types;
static int is_vehicle_type(DWORD t);
static void spawn_record(int sm, BYTE *buf);
static void __cdecl my_mapcreate(int sm, BYTE *buf)
{
    BYTE *ra = (BYTE *)_ReturnAddress();
    spawn_record(sm, buf);
    if (g_mapmode && *g_mapmode == 4 && (ra == g_map_ret1 || ra == g_map_ret2) && buf && g_buftype2) {
        DWORD t = (DWORD)g_buftype2(buf); int k;
        if (dedupe_type(t)) {
            g_map_skipped++;
            for (k = 0; k < g_map_skip_types; k++) if (g_map_skip_type[k] == t) break;
            if (k == g_map_skip_types && k < 24) { g_map_skip_type[k] = t; g_map_skip_n[k] = 0; g_map_skip_types++; }
            if (k < 24) g_map_skip_n[k]++;
            if (g_map_skip_logs < 8 && (g_map_skipped == 1 || g_map_skipped % 50 == 0)) {
                char line[400], nm[5]; int o = 0; g_map_skip_logs++;
                for (k = 0; k < g_map_skip_types && o < 360; k++) { tname(g_map_skip_type[k], nm); o += _snprintf(line + o, sizeof line - o - 1, " %s:%d", nm, g_map_skip_n[k]); }
                line[o] = 0;
                logf("guest: skipped %d actors from our own map data (%s) - the host's copies are used:%s",
                     g_map_skipped, ra == g_map_ret1 ? "map load" : "condition respawn", line);
            }
            return;
        }
    }
    o_mapcreate(sm, buf);
}
/* 0.16.21/22: the host's own spawners make their objects with EN_GetFreePID(1) = a LOCAL pid (0xC01..0xFFE),
 * and local entities are never sent to other machines: traffic cars (carNewFrame - only their drivers were
 * global, so guests got a hidden driver in an invisible car), wandering NPCs (ramblerNewFrame), roadside
 * encounters (pbNewFrame), patrols (patrolNewFrame), jaguars, random bodies (ftmSpawn). Each of those
 * "call [EN_GetFreePID]" now calls host_spawn_pid(): a GLOBAL pid (sent to guests), remembered with its type
 * so a host save leaves these temporary objects out (they never were in saves - the game re-spawns them). */
typedef long (__cdecl *fn_getpid1)(int);
static fn_getpid1 g_real_getpid; static int g_traffic_global;
static DWORD g_spawn_type[0xC01];                      /* pid -> type it was made for (0 = not ours) */
static int g_spawn_counts[8];
struct spawn_site { DWORD rva; DWORD type; const char *what; };
static const struct spawn_site g_spawn_sites[] = {
    { 0xA82F1, 'ecar', "traffic cars" }, { 0xC162B, 'enpc', "wandering NPCs" }, { 0xBEC96, 'enpc', "roadside encounters" },
    { 0xBF702, 'mhtm', "patrols" }, { 0xB2D74, 'mjgr', "jaguars" }, { 0xAF51B, 'body', "random bodies" } };
static BYTE g_spawn_stub[6][16];
static long __cdecl host_spawn_pid(int site, int type_arg)
{
    long p; (void)type_arg;
    p = g_real_getpid ? g_real_getpid(2) : 0;
    if (p > 0 && p <= 0xC00 && site >= 0 && site < 6) { g_spawn_type[p] = g_spawn_sites[site].type; g_spawn_counts[site]++; }
    return p;
}
/* 0.16.23: t_car::svRcvMsg (frame message) puts the driver on the seat every frame and writes the DRIVER's
 * rigid body (+0x928)+0xFC (game +0x2CB8E). On the host the guest's player has no rigid body (its PC simulates
 * it), so a guest driving a host car crashed the host at +0x2CB99 (crash.txt). No rigid body -> skip that write. */
static BYTE *g_drv_back, *g_drv_skip;
__declspec(naked) static void car_driver_guard(void)
{
    __asm {
        mov eax, dword ptr [esi + 928h]
        test eax, eax
        jz norb
        jmp dword ptr [g_drv_back]
    norb:
        fstp st(0)
        jmp dword ptr [g_drv_skip]
    }
}
static void hook_car_driver_guard(BYTE *g)
{
    static const BYTE want[] = { 0x8B, 0x86, 0x28, 0x09, 0x00, 0x00, 0x05, 0xFC, 0x00, 0x00, 0x00, 0xD9, 0x18 };
    BYTE *a = g + 0x2CB8E; DWORD old;
    if (memcmp(a, want, sizeof want)) { logf("car driver guard: bytes differ, not patched"); return; }
    g_drv_back = a + 6; g_drv_skip = g + 0x2CBA9;
    VirtualProtect(a, 6, PAGE_EXECUTE_READWRITE, &old);
    a[0] = 0xE9; *(int *)(a + 1) = (int)((BYTE *)car_driver_guard - (a + 5)); a[5] = 0x90;
    VirtualProtect(a, 6, old, &old); FlushInstructionCache(GetCurrentProcess(), a, 6);
    logf("0.16.23: car driver guard on (a driver without a rigid body - a guest's player - no longer crashes the car code)");
}
static void hook_traffic_global(BYTE *g)
{
    HMODULE v = GetModuleHandleA("vital.dll"); int i, done = 0; DWORD old;
    if (!GetPrivateProfileIntA("coop", "host_traffic_global", 1, g_ini)) return;
    g_real_getpid = (fn_getpid1)GetProcAddress(v, "EN_GetFreePID");
    if (!g_real_getpid) g_real_getpid = (fn_getpid1)GetProcAddress(v, "?EN_GetFreePID@@YAJH@Z");
    if (!g_real_getpid) { logf("host: spawner pid patch: EN_GetFreePID not found"); return; }
    VirtualProtect(g_spawn_stub, sizeof g_spawn_stub, PAGE_EXECUTE_READWRITE, &old);
    for (i = 0; i < 6; i++) {
        BYTE *a = g + g_spawn_sites[i].rva, *st = g_spawn_stub[i];
        void **imp; if (a[0] != 0xFF || a[1] != 0x15) { logf("host: spawner pid patch: %s bytes differ, skipped", g_spawn_sites[i].what); continue; }
        imp = *(void ***)(a + 2); if (IsBadReadPtr(imp, 4) || *imp != (void *)g_real_getpid) { logf("host: spawner pid patch: %s is not EN_GetFreePID, skipped", g_spawn_sites[i].what); continue; }
        /* stub: push site; call host_spawn_pid; add esp,4; ret   (the caller's own "push 1" stays its argument) */
        st[0] = 0x6A; st[1] = (BYTE)i;
        st[2] = 0xE8; *(int *)(st + 3) = (int)((BYTE *)host_spawn_pid - (st + 7));
        st[7] = 0x83; st[8] = 0xC4; st[9] = 0x04; st[10] = 0xC3;
        VirtualProtect(a, 6, PAGE_EXECUTE_READWRITE, &old);
        a[0] = 0xE8; *(int *)(a + 1) = (int)(st - (a + 5)); a[5] = 0x90;
        VirtualProtect(a, 6, old, &old); FlushInstructionCache(GetCurrentProcess(), a, 6);
        done++;
    }
    g_traffic_global = done > 0;
    logf("host: %d of 6 spawners (traffic, wandering NPCs, encounters, patrols, jaguars, bodies) now make global pids - guests see them", done);
}
/* objects made by those spawners that still exist (left out of host saves) */
static int traffic_pids(short *out, int max)
{
    int p, n = 0;
    if (!g_traffic_global) return 0;
    for (p = 1; p <= 0xC00 && n < max; p++) {
        BYTE *e = (BYTE *)V.sv_ent[p];
        if (!g_spawn_type[p]) continue;
        if (!e || IsBadReadPtr(e, 12) || *(DWORD *)(e + 8) != g_spawn_type[p]) { if (!e) g_spawn_type[p] = 0; continue; }
        out[n++] = (short)p;
    }
    return n;
}
static void hook_map_npcs(HMODULE game)
{
    BYTE *g = (BYTE *)game; void **slot = find_iat(game, "vital.dll", "?stCreateEntity@@YAXHPAE@Z");
    g_buftype2 = (fn_buftype2)GetProcAddress(GetModuleHandleA("vital.dll"), "?pwGetBufferType@@YAJPAE@Z");
    g_mapmode = (int *)GetProcAddress(GetModuleHandleA("vital.dll"), "?stMode@@3HA");
    if (!slot || !g_buftype2 || !g_mapmode || g[0xB6530] != 0xFF || g[0xB6531] != 0x15 || g[0xB6FFC] != 0xFF || g[0xB6FFD] != 0x15 ||
        *(void ***)(g + 0xB6532) != slot || *(void ***)(g + 0xB6FFE) != slot) { logf("guest: map actor filter NOT installed (bytes differ)"); return; }
    g_map_ret1 = g + 0xB6536; g_map_ret2 = g + 0xB7002;
    o_mapcreate = (fn_mapcreate)patch_iat(slot, (void *)my_mapcreate);
    logf("%s", *g_mapmode == 3 || !_stricmp(g_mode, "host") ? "host: map create hook on (spawn templates)" : "guest: map actor filter on (our own map NPCs/animals/bodies are not created; the host's are shown)");
}

/* guest, every 2 s once in-game: remove our own networked copies of NPCs/animals/bodies/vehicles when the host
 * sends that type too (so we only see the host's ones, which the host moves and runs) */
static void guest_dedupe(DWORD since_ready)
{
    static DWORD srv_types[64]; int nsrv = 0, p, k, removed = 0, keep[4];
    static const int fs[4] = { 10, 0, 1, 4 };
    static int total, logged;
    static DWORD rtype[32]; static int rcount[32]; int nr = 0;
    if (!g_dedupe_on || since_ready < 10000 || !g_enremove) return;
    for (k = 0; k < 4; k++) keep[k] = V.clfocus(fs[k]);
    for (p = 1; p <= 0xC00 && nsrv < 64; p++) {          /* types the host has sent us */
        BYTE *e = (BYTE *)g_cl_ent[p]; DWORD t;
        if (!e || V.sv_ent[p] || IsBadReadPtr(e, 12)) continue;
        t = *(DWORD *)(e + 8);
        if (!dedupe_type(t)) continue;
        for (k = 0; k < nsrv; k++) if (srv_types[k] == t) break;
        if (k == nsrv) srv_types[nsrv++] = t;
    }
    if (!nsrv) return;
    for (p = 1; p < 4096 && removed < 40; p++) {
        BYTE *e = (BYTE *)V.sv_ent[p]; DWORD t;
        if (!e || IsBadReadPtr(e, 0x1a8)) continue;
        if (p == keep[0] || p == keep[1] || p == keep[2] || p == keep[3]) continue;
        t = *(DWORD *)(e + 8);
        if (!dedupe_type(t) || !(e[0x39] & 0x80) || (e[0x3A] & 0x80)) continue;
        for (k = 0; k < nsrv; k++) if (srv_types[k] == t) break;
        if (k == nsrv) continue;
        g_enremove(e);
        removed++;
        for (k = 0; k < nr; k++) if (rtype[k] == t) break;
        if (k == nr && nr < 32) { rtype[nr] = t; rcount[nr++] = 0; }
        if (k < 32) rcount[k]++;
    }
    total += removed;
    if (removed && logged++ < 12) {
        char line[512], nm[5]; int o = 0;
        for (k = 0; k < nr; k++) { tname(rtype[k], nm); o += _snprintf(line + o, sizeof line - o - 1, " %s:%d", nm, rcount[k]); }
        line[o] = 0;
        logf("guest: removed %d own copies of host-run things (total %d):%s", removed, total, line);
    }
}

/* both sides, every 2 s: what weapon each player has; on the host also give a guest's player a wpnm */
/* 0.14.5 host: NPC AI picks targets from the side tables (sideinfo, game +0x4C8290: 16 sides x 0x290 bytes,
 * sorted DWORD pids, count at +0x200; sideGetEnemyUnit reads them). t_player::AdjustNewParams puts a player in
 * with sideAdd(pid, byte +0xAFC), but the guest's player made from net message 0x73 never got there, so NPCs
 * only ever saw the host. Put every guest player on the host player's side. */
typedef void (__cdecl *fn_sideadd)(short pid, int side);
static fn_sideadd g_sideadd;
static int g_side_on = -1, g_host_side = -1, g_side_logs;
static int side_of(BYTE *g, int pid)
{
    int s, i;
    for (s = 0; s < 16; s++) {
        int *list = (int *)(g + 0x4C8290 + s * 0x290), n = list[0x80];
        if (n < 0 || n > 0x80) continue;
        for (i = 0; i < n; i++) if (list[i] == pid) return s;
    }
    return -1;
}
static void side_check(int p, BYTE *sv)
{
    BYTE *g = (BYTE *)GetModuleHandleA("game.dll"); int owner, cur, want;
    if (!g) return;
    if (g_side_on < 0) {
        g_side_on = GetPrivateProfileIntA("coop", "npcs_target_guest", 1, g_ini);
        g_sideadd = (fn_sideadd)GetProcAddress((HMODULE)g, "?sideAdd@@YAXFH@Z");
        if (!g_sideadd && g[0xC5BA0] == 0x53 && g[0xC5BA1] == 0x8B) g_sideadd = (fn_sideadd)(g + 0xC5BA0);
        logf("host: npcs_target_guest=%d sideAdd %p", g_side_on, (void *)g_sideadd);
    }
    if (!g_side_on || !g_sideadd || !is_play(sv)) return;
    owner = *(int *)(sv + 0x1a4);
    cur = side_of(g, p);
    if (owner == 0) {
        if (cur >= 0 && cur != g_host_side) { g_host_side = cur; logf("host: our player %d is on side %d (byte %d)", p, cur, sv[0xAFC]); }
        return;
    }
    if (cur >= 0) return;
    want = g_host_side >= 0 ? g_host_side : (g_side_logs >= 5 && sv[0xAFC] < 16 ? sv[0xAFC] : -1);
    if (want < 0) { if (g_side_logs++ < 5) logf("host: guest player %d has no side yet (host side unknown)", p); return; }
    g_sideadd((short)p, want);
    logf("host: guest player %d added to side %d (own byte %d) -> now side %d, NPCs can target it", p, want, sv[0xAFC], side_of(g, p));
}

static void weapon_check(int host)
{
    static DWORD last; static int logged, fixes;
    DWORD now = GetTickCount(); int p;
    if (now - last < 2000) return;
    last = now;
    for (p = 1; p < 4096; p++) {
        BYTE *sv = (BYTE *)V.sv_ent[p], *cl = (BYTE *)g_cl_ent[p], *w = NULL, *cw = NULL;
        char nm[5] = "-";
        if (!is_play(sv) && !is_play(cl)) continue;
        if (sv && (!is_play(sv) || IsBadReadPtr(sv, 0x1A2E4))) sv = NULL;
        if (cl && (!is_play(cl) || IsBadReadPtr(cl, 0x1A2E4))) cl = NULL;
        if (!sv && !cl) continue;
        if (sv) w = *(BYTE **)(sv + 0x1A098);
        if (cl) cw = *(BYTE **)(cl + 0x1A098);
        if (w && !IsBadReadPtr(w, 12)) tname(*(DWORD *)(w + 8), nm);
        if (logged < 40 && (logged < 6 || now % 10000 < 2000)) {
            logged++;
            logf("weapon: player %d sv=%p cl=%p%s owner=%d | sv weapon %p (%s, pid %d) cl weapon %p | kind %d code %d",
                 p, sv, cl, sv == cl ? " (same)" : "", sv ? *(int *)(sv + 0x1a4) : -1, w, nm,
                 sv ? *(short *)(sv + 0x1A1D6) : -1, cw, (sv ? sv : cl)[0x100E4], *(short *)((sv ? sv : cl) + 0x100B8));
        }
        if (host && sv) side_check(p, sv);
        if (host && g_weapon_fix && g_createweapon && sv && is_play(sv) && *(int *)(sv + 0x1a4) != 0 && !w && fixes < 20) {
            fixes++;
            g_createweapon(sv, NULL);
            logf("weapon: host made a weapon model for guest player %d -> %p (pid %d)", p, *(void **)(sv + 0x1A098), *(short *)(sv + 0x1A1D6));
        }
    }
}

/* ---- guest "use" on doors/buttons. StateManual calls doSendPlayerClick(target pid, a, b) (game +0x8700, call
 * sites +0x73D98 door, +0x73DEF button). In stMode 4 that only sends msg 0x9E to the host, whose ParseReliable
 * opens sv_ent[pid] - but the guest's doors have LOCAL pids, so nothing (or a random host entity) was clicked,
 * and the guest's own door never opened. Now: open the guest's own door like ParseReliable does
 * (scenaryClickOnDoor(e+0x8EC) -> vcall +0x8C(2,a,b); buttons scenaryClickOnButton(e+0x8EC, pid) -> vcall
 * +0x90(2,a)), and send the host the pid of ITS matching door (same type, same place). ---- */
typedef void (__cdecl *fn_click)(int pid, int a, int b);
typedef int (__cdecl *fn_cdoor)(int id);
typedef int (__cdecl *fn_cbtn)(int id, int pid);
typedef void (__fastcall *fn_this3)(void *self, void *edx, int x, int y, int z);
typedef void (__fastcall *fn_this2)(void *self, void *edx, int x, int y);
static fn_click o_click;
static fn_cdoor g_cdoor;
static fn_cbtn g_cbtn;
static int patch_call(BYTE *at, BYTE *expect_target, void *to);

static int match_host_entity(BYTE *e)
{
    DWORD t = *(DWORD *)(e + 8); float *o = (float *)(e + 0x20), best = 300.0f * 300.0f; int p, hit = 0;
    for (p = 1; p <= 0xC00; p++) {
        BYTE *c = (BYTE *)g_cl_ent[p]; float dx, dy, dz, d;
        if (!c || V.sv_ent[p] || IsBadReadPtr(c, 0x2c) || *(DWORD *)(c + 8) != t) continue;
        dx = ((float *)(c + 0x20))[0] - o[0]; dy = ((float *)(c + 0x20))[1] - o[1]; dz = ((float *)(c + 0x20))[2] - o[2];
        d = dx * dx + dy * dy + dz * dz;
        if (d < best) { best = d; hit = p; }
    }
    return hit;
}

static DWORD g_door_clicked[4096];
static short g_door_host[4096];      /* guest door pid -> host door pid (0 unknown, -1 none) */
static BYTE g_door_flips[4096];

/* 0.14.4 guest, every 0.5 s: a door the HOST opened only opened the host's copy here; the guest's own copy
 * (same place, the one that blocks the guest) stayed shut. Put our nearby doors into the host door's state
 * (open flag t_animdoor +0x97C bit 4, sent in its net table). Gives up on a door after 3 tries. */
static void guest_door_mirror(void)
{
    static DWORD last; static int logged; DWORD now = GetTickCount(); int p, f10, n = 0; BYTE *me; float *mp;
    if (now - last < 500) return;
    last = now;
    f10 = V.clfocus(10);
    me = (f10 > 0 && f10 < 4096) ? (BYTE *)V.sv_ent[f10] : NULL;
    if (!me || IsBadReadPtr(me, 0x2c)) return;
    mp = (float *)(me + 0x20);
    for (p = 1; p < 4096 && n < 64; p++) {
        BYTE *e = (BYTE *)V.sv_ent[p], *h; float dx, dz; int hp;
        if (!e || IsBadReadPtr(e, 0x980) || *(DWORD *)(e + 8) != 'andr') continue;
        dx = ((float *)(e + 0x20))[0] - mp[0]; dz = ((float *)(e + 0x20))[2] - mp[2];
        if (dx * dx + dz * dz > 4000.0f * 4000.0f) continue;
        n++;
        if (g_door_host[p] < 0 || g_door_flips[p] >= 3) continue;
        hp = g_door_host[p];
        if (!hp || !g_cl_ent[hp] || *(DWORD *)((BYTE *)g_cl_ent[hp] + 8) != 'andr') {
            hp = match_host_entity(e);
            g_door_host[p] = (short)(hp ? hp : -1);
            if (!hp) continue;
        }
        h = (BYTE *)g_cl_ent[hp];
        if (!h || IsBadReadPtr(h, 0x980)) continue;
        if (((h[0x97C] ^ e[0x97C]) & 4) == 0) { g_door_flips[p] = 0; continue; }
        if (now - g_door_clicked[p] < 3000) continue;       /* our own click is still on its way */
        ((fn_this3)(*(void ***)e)[0x8C / 4])(e, NULL, 2, 1, 0);
        g_door_clicked[p] = now;
        g_door_flips[p]++;
        if (logged++ < 20) logf("guest: door %d follows the host's door %d (now %s)", p, hp, (e[0x97C] & 4) ? "flag set" : "flag clear");
    }
}

static void __cdecl my_click(int pid32, int a, int b)
{
    int pid = (short)pid32; static int logged;
    BYTE *e = (pid > 0 && pid < 4096) ? (BYTE *)V.sv_ent[pid] : NULL;
    if (*V.mode != 4 || !e || IsBadReadPtr(e, 0x8F0)) { o_click(pid32, a, b); return; }
    {   /* 0.14.4: one key press sends the click ~4 times (0.2 s apart) and t_animdoor::svSignal TOGGLES the
         * door (xor +0x97C,4), so it ended closed again here and on the host. One click per door per 1.5 s. */
        static int last_pid; static DWORD last_t; DWORD now = GetTickCount();
        if (pid == last_pid && now - last_t < 1500) return;
        last_pid = pid; last_t = now;
        g_door_clicked[pid] = now;
    }
    {
        DWORD t = *(DWORD *)(e + 8); int host_pid = match_host_entity(e), opened = 0; char nm[5];
        if (t == 'andr' && g_cdoor && g_cdoor(*(short *)(e + 0x8EC))) {
            ((fn_this3)(*(void ***)e)[0x8C / 4])(e, NULL, 2, a, b); opened = 1;
        } else if (t == 'abtn' && g_cbtn && g_cbtn(*(short *)(e + 0x8EC), *(short *)(e + 0x14))) {
            ((fn_this2)(*(void ***)e)[0x90 / 4])(e, NULL, 2, a); opened = 1;
        }
        if (host_pid) o_click(host_pid, a, b);
        tname(t, nm);
        if (logged++ < 30) logf("guest: used %s pid %d (opened here: %d) -> host's pid %d%s", nm, pid, opened, host_pid, host_pid ? "" : " (no match, host not told)");
    }
}

/* ==== 0.14 ================================================================================================
 * a) incoming game messages (gameParseReliable +0x15000 -> ParseReliable +0x18810, msg id in EAX): logged for
 *    0x73 respawn, 0x83 bullet hit, 0x99 vehicle use, 0x9E door click, to see what really arrives.
 * b) bullets: bmSendShotObject (+0xA61D0) reports a hit to the host (msg 0x83, only that in stMode 4) - but
 *    only if sv_ent[hit pid] exists (+0xA47DB, +0xA6191). The host's NPCs exist only in the guest's cl_ent, so
 *    no hit was ever reported. Guest: those two checks look at cl_ent, and a hit on one of the guest's own
 *    objects is translated to the host's matching object (or dropped).
 * c) vehicles: VehicleUse (+0xCD8C0) sends msg 0x99 only to the host in stMode 4, so the guest's own cars
 *    never reacted. For a guest-local vehicle the call runs as stMode 1 (machine 1 = the guest itself).
 * d) respawn: nothing respawns a dead player in this mode. The host watches every player (host: focus 10,
 *    guests: player table +0x100, or a "dead" note from the guest over the side channel) and 8 s after a death
 *    creates a new player next to another living player, like gamecodeNewFrame's MP respawn: doCreatePlayer
 *    (+0x8230, pid in AX) for the host, msg 0x73 for a guest, then svSetFocus 4/1/0/10. ---- */
static BYTE *g_parse_rel, *g_shotobj, *g_vehuse_tramp;
static int g_respawn_on = 1;
#define T_DCAM 0x6463616D

static BYTE *local_player(void);
static int __cdecl my_gpr(void *pkt, int msg, int from)
{
    static int cnt[6]; int r, k = msg == 0x73 ? 0 : msg == 0x83 ? 1 : msg == 0x99 ? 2 : msg == 0x9E ? 3 : msg == 0x78 ? 4 : msg == 0x79 ? 5 : -1;
    BYTE *fn = g_parse_rel, *me = NULL; int own = 0;
    if (k >= 0 && cnt[k]++ < 15) logf("net in: game message 0x%X (arg %d)", msg, from);
    /* 0.16 guest: 0x79 = "the host gave you this item"; DoInventoryAdd only runs if our player's owner
     * field (+0x1A4) is 0 (a local player). Make sure it is for the call. */
    if (msg == 0x79 && *V.mode == 4 && (me = local_player()) != NULL && !IsBadWritePtr(me + 0x1A4, 4)) {
        own = *(int *)(me + 0x1A4); *(int *)(me + 0x1A4) = 0;
    }
    __asm {
        mov eax, msg
        push from
        push pkt
        call fn
        add esp, 8
        mov r, eax
    }
    if (me) { *(int *)(me + 0x1A4) = own; if (cnt[5] < 15) logf("guest: host gave us an item (our player's owner field was %d)", own); }
    return r;
}

static void __cdecl my_shotobj(int pid32, void *bullet, void *hp)
{
    static int logged; int pid = (short)pid32, orig = pid; char nm[5] = "-";
    BYTE *fn = g_shotobj;
    if (*V.mode == 4 && pid > 0 && pid < 4096) {
        BYTE *c = (BYTE *)g_cl_ent[pid];
        if (V.sv_ent[pid]) {                        /* one of the guest's own objects */
            pid = match_host_entity((BYTE *)V.sv_ent[pid]);
            if (!pid) { if (logged++ < 30) logf("guest: hit own object %d, no host match, dropped", orig); return; }
            c = (BYTE *)g_cl_ent[pid];
        }
        if (c && !IsBadReadPtr(c, 12)) tname(*(DWORD *)(c + 8), nm);
        {   /* the hit message carries the shooter (bullet +2). Make sure it is our player, a pid the host knows */
            short *shooter = (short *)((BYTE *)bullet + 2); int me = V.clfocus(10), was = -1;
            if (bullet && !IsBadWritePtr(shooter, 2)) {
                was = *shooter;
                if (me > 0 && me <= 0xC00 && (was <= 0 || was > 0xC00 || !is_play(V.sv_ent[was]))) *shooter = (short)me;
            }
            if (logged++ < 30) logf("guest: bullet hit %s pid %d (was %d) -> host, shooter %d (was %d)", nm, pid, orig, bullet ? *shooter : -1, was);
        }
    }
    __asm {
        push hp
        push bullet
        push pid
        call fn
        add esp, 12
    }
}

/* ---- 0.14.3 host: a guest's hit (msg 0x83) ends in bmShotObject(shooter, target, origin, ...) (+0xA5430, called
 * at +0x18F4D). It treats a shooter whose owner (+0x1A4) is not 0 as "not a player". For the call the guest's
 * player counts as a local player, and target health (+0x1F4) is logged before/after. ---- */
typedef void (__cdecl *fn_bmshot)(int, int, void *, int, int, int, int, int);
static fn_bmshot o_bmshot;
/* 0.16.13 host: co-op difficulty - tougher enemies. Human NPCs (t_npc 'enpc', t_mhitman 'mhtm') keep their health
 * as a float at +0x934 (1 = full); each hit adds a fixed amount per body part (t_npc::shot +0x59D10: head -2,
 * torso about -0.3..-0.7) and they die at 0. For a player's hit the health is multiplied by the toughness
 * before the game applies the hit and divided after, so the hit does 1/toughness of its damage. A hit that
 * kills with the multiplied health also kills here (head shots stay instant). ini enemy_toughness:
 * 0 = auto (1 + 0.5 per extra player), 1 = off, or a fixed multiplier. */
static float g_tough_ini = -1.0f, g_tough_set = -1.0f;   /* g_tough_set: admin override, <0 = use the ini */
static float coop_players(void)
{
    int i, n = 1; DWORD now = GetTickCount();
    for (i = 0; i < 8; i++) if (g_guest_seen[i] && now - g_guest_seen[i] < 15000) n++;
    return (float)n;
}
static float tough_mult(void)
{
    float t = g_tough_set >= 0 ? g_tough_set : g_tough_ini;
    if (t <= 0) t = 1.0f + 0.5f * (coop_players() - 1.0f);
    if (t < 0.1f) t = 0.1f; if (t > 20.0f) t = 20.0f;
    return t;
}
static int tough_target(BYTE *e)
{
    DWORD t;
    if (!e || IsBadReadPtr(e, 0x940)) return 0;
    t = *(DWORD *)(e + 8);
    return (t == 'enpc' || t == 'mhtm') && *(int *)(e + 0x938) != 0xA && *(float *)(e + 0x934) > 0;
}
static void __cdecl my_bmshot(int shooter, int target, void *org, int a3, int a4, int a5, int a6, int a7)
{
    static int logged; int s = (short)shooter, t = (short)target, own = -1;
    BYTE *se = (s > 0 && s < 4096) ? (BYTE *)V.sv_ent[s] : NULL, *te = (t > 0 && t < 4096) ? (BYTE *)V.sv_ent[t] : NULL;
    float h0 = -1, h1 = -1; char sn[5] = "-", tn[5] = "-";
    if (se && !IsBadReadPtr(se, 0x1a8)) { tname(*(DWORD *)(se + 8), sn); own = *(int *)(se + 0x1a4); }
    if (te && !IsBadReadPtr(te, 0x940)) { tname(*(DWORD *)(te + 8), tn); h0 = *(float *)(te + 0x934); }
    if (se && own > 0 && is_play(se)) *(int *)(se + 0x1a4) = 0;
    {   float m = (is_play(se) && tough_target(te)) ? tough_mult() : 1.0f, hb = 0, ha = 0; static int tlogs;
        if (m != 1.0f) { hb = *(float *)(te + 0x934); *(float *)(te + 0x934) = hb * m; }
        o_bmshot(shooter, target, org, a3, a4, a5, a6, a7);
        if (m != 1.0f && te == (BYTE *)V.sv_ent[t] && !IsBadReadPtr(te, 0x940)) {
            ha = *(float *)(te + 0x934);
            if (ha > 0) *(float *)(te + 0x934) = ha / m;
            if (tlogs++ < 25) logf("host: toughness x%.2f: player %d hit %s %d, health %.2f -> %.2f%s", m, s, tn, t, hb,
                                   ha > 0 ? ha / m : ha, ha > 0 ? "" : " (killed)");
        }
    }
    if (se && own > 0 && is_play(se)) *(int *)(se + 0x1a4) = own;
    te = (t > 0 && t < 4096) ? (BYTE *)V.sv_ent[t] : NULL;
    if (te && !IsBadReadPtr(te, 0x940)) h1 = *(float *)(te + 0x934);
    if (logged++ < 30) logf("host: guest hit: shooter %d %s (owner %d) -> target %d %s, health %.1f -> %.1f, weapon %d", s, sn, own, t, tn, h0, h1, a4);
}

typedef void (__cdecl *fn_vehuse)(int veh, DWORD a, int b, int c);
static int g_mycar_used;
static void car_borrow(int pid);
static int ncar_on(void); static int is_host_car(int c); static void ncar_request(int car, int cmd);
/* VehicleUse(user, car, cmd, flag): user = the player, car = the vehicle (0.16.19: the old names were swapped) */
static void __cdecl my_vehuse(int user32, DWORD car32, int cmd, int flag)
{
    static int logged; int car = (short)car32;
    fn_vehuse o = (fn_vehuse)g_vehuse_tramp;
    if (*V.mode == 4 && car > 0 && car < 4096 && V.sv_ent[car]) {            /* one of the guest's own cars */
        *V.mode = 1; o(user32, car32, cmd, flag); *V.mode = 4;
        g_mycar_used = car;
        if (logged++ < 20) logf("guest: own vehicle %d use (player %d, cmd %d, flag %d) handled here", car, (short)user32, cmd, flag);
        return;
    }
    if (*V.mode == 4 && ncar_on() && is_host_car(car) && (cmd == 2 || cmd == 7)) {   /* 0.16.19: the host's car */
        static DWORD last; if (GetTickCount() - last > 700) { last = GetTickCount(); ncar_request(car, cmd); }
        return;
    }
    if (*V.mode == 4 && logged++ < 20) logf("guest: vehicle %d use (player %d, cmd %d, flag %d) sent to host", car, (short)user32, cmd, flag);
    o(user32, car32, cmd, flag);
}

static void call_create_player(BYTE *g, int pid, float *pos, int flag)
{
    BYTE *fn = g + 0x8230; float ang = 0.0f;
    __asm {
        push flag
        push ang
        push pos
        mov eax, pid
        call fn
        add esp, 12
    }
}

static int other_player_pos(int dead_pid, float *out)
{
    int p;
    for (p = 1; p < 4096; p++) {
        BYTE *e = (BYTE *)V.sv_ent[p];
        if (p == dead_pid || !is_play(e) || IsBadReadPtr(e, 0x2c)) continue;
        memcpy(out, e + 0x20, 12); out[0] += 150.0f;
        return p;
    }
    return 0;
}

static void do_respawn(BYTE *g, int m, int old_pid, float *lastpos)
{
    BYTE *info = player_info(m), bp[64], buf[256]; float pos[3]; int np, near_pid, f0 = V.clfocus(0);
    near_pid = other_player_pos(old_pid, pos);
    if (!near_pid) memcpy(pos, lastpos, sizeof pos);
    np = V.getpid(2);
    if (np <= 0 || np > 0xC00) { pid_sweep("respawn"); np = V.getpid(2); }
    if (np <= 0 || np > 0xC00) { logf("respawn: no free entity id for machine %d", m); return; }
    *(short *)(info + 0x100) = (short)np;
    if (m == 1) call_create_player(g, np, pos, *(int *)(g + 0x11F4B4));
    else {
        memset(bp, 0, sizeof bp); V.bpinit(bp, buf);
        V.bpwrite(bp, &np, 16); V.bporigin(bp, pos); V.bpangle(bp, 0.0f);
        V.svsend((unsigned char)m, 0x73, bp);
    }
    V.svfocus((unsigned short)m, 4, np); V.svfocus((unsigned short)m, 1, np);
    V.svfocus((unsigned short)m, 0, np); V.svfocus((unsigned short)m, 10, np);
    if (m == 1 && f0 > 0 && f0 < 4096 && V.sv_ent[f0] && *(DWORD *)((BYTE *)V.sv_ent[f0] + 8) == T_DCAM && g_enremove)
        g_enremove(V.sv_ent[f0]);
    logf("respawn: machine %d (%s) back as pid %d at %.0f %.0f %.0f (%s)", m, m == 1 ? "host" : (char *)info + 1, np,
         pos[0], pos[1], pos[2], near_pid ? "next to another player" : "where it died");
}

static void respawn_tick(BYTE *g)
{
    static DWORD last, dead_since[32]; static int seen_alive[32], lastpid[32]; static float lastpos[32][3];
    DWORD now = GetTickCount(); int m;
    if (!g_respawn_on || now - last < 1000) return;
    last = now;
    for (m = 1; m < 31; m++) {
        int pid, alive; BYTE *e;
        if (m >= 2 && *(int *)(V.machine + m * 0xd8c + 4) != 2) { dead_since[m] = 0; seen_alive[m] = 0; continue; }
        pid = m == 1 ? V.clfocus(10) : *(short *)(player_info(m) + 0x100);
        if (pid <= 0 || pid >= 4096) continue;
        e = (BYTE *)V.sv_ent[pid];
        alive = is_play(e);
        if (m == 1 && alive) {                      /* the host's death camera takes focus 0 */
            int f0 = V.clfocus(0); BYTE *c = (f0 > 0 && f0 < 4096) ? (BYTE *)V.sv_ent[f0] : NULL;
            if (c && !IsBadReadPtr(c, 12) && *(DWORD *)(c + 8) == T_DCAM) alive = 0;
        }
        if (m >= 2 && g_dead_report_pid == pid) alive = 0;
        if (alive) { memcpy(lastpos[m], e + 0x20, 12); seen_alive[m] = 1; lastpid[m] = pid; dead_since[m] = 0; continue; }
        if (!seen_alive[m]) continue;
        if (!dead_since[m]) { dead_since[m] = now; logf("respawn: machine %d player %d died, respawn in 8 s", m, pid); continue; }
        if (now - dead_since[m] < 8000) continue;
        do_respawn(g, m, pid, lastpos[m]);
        if (g_dead_report_pid == pid) g_dead_report_pid = 0;
        dead_since[m] = 0; seen_alive[m] = 0;
    }
}

static void guest_death_tick(void)
{
    static DWORD since, last; static int lastpid;
    DWORD now = GetTickCount(); int f10 = V.clfocus(10), f0 = V.clfocus(0), dead; BYTE *c;
    c = (f0 > 0 && f0 < 4096) ? (BYTE *)(V.sv_ent[f0] ? V.sv_ent[f0] : g_cl_ent[f0]) : NULL;
    dead = !(f10 > 0 && f10 < 4096 && is_play(V.sv_ent[f10])) || (c && !IsBadReadPtr(c, 12) && *(DWORD *)(c + 8) == T_DCAM);
    if (!dead) { lastpid = f10; since = 0; return; }
    if (!lastpid) return;
    if (!since) { since = now; logf("guest: our player %d died, asking the host for a respawn", lastpid); }
    if (now - since > 3000 && now - last > 2000 && g_sync != INVALID_SOCKET) {
        struct sync_pkt h; last = now;
        memset(&h, 0, sizeof h); h.magic = SYNC_MAGIC; h.kind = 3; h.seq = (DWORD)lastpid;
        sendto(g_sync, (char *)&h, sizeof h, 0, (struct sockaddr *)&g_sync_host, sizeof g_sync_host);
    }
}

/* =====================================================================================================
 * 0.15: saving, quests, reputation, guest profile, admin console.
 *  - SAVE: vital lsmSaveFile returns 0 at once unless stMode == 1 (single player), so in co-op the menu
 *    wrote the slot's ini/screenshot but no game file. Host: run the save body anyway, with stMode 1 for
 *    the call, and with the guests' players (+ their weapon models) taken out of sv_ent/cl_ent so the
 *    save is a clean single-player world. Guest: its world is a copy, so it saves its CHARACTER instead
 *    (coop_profile.ini next to bp_coop.ini: money +0x1014C, 14 experience floats +0x1A208, inventory).
 *  - QUESTS: game.dll missionSave (+0xBA670, buffer in ECX) / missionLoad (+0xBA7A0, buffer in EAX) are
 *    pure data (128 mission slots of 0x41D0 at +0x292BF0 + a few globals). The host sends that blob over
 *    the side channel when it changes; the guest loads it, so its PDA / target marker follow the host.
 *  - REPUTATION: sideinfo[16] rank floats at game +0x4C851C + side*0x290 (sideGetRank/sideSetRank). Host
 *    sends all 16 every 2 s, the guest applies changed ones with sideSetRank (runs sideUpdatePlayer).
 *  - ADMIN: a console window (admin_console=1); commands run on the game thread. Teleport = the same
 *    fields the game's own teleport sets (entity +0x20, rigid body (+0x928) +0xFC); a remote player is
 *    moved by ITS machine (side channel kind 6), since each machine owns its own player's movement.
 * ===================================================================================================== */
typedef void (__cdecl *fn_v15)(void);
static float *g_worigin;
#define K_RANKS 4
#define K_MISSION 5
#define K_TP 6
#define K_CMD 7
#define MS_CHUNK 1200
#define MS_MAX (1 << 20)
#pragma pack(push, 1)
struct ext_hdr { DWORD magic, kind, seq; };
struct ext_ranks { struct ext_hdr h; float r[16]; };
struct ext_ms { struct ext_hdr h; DWORD ver, total, off; WORD len; BYTE d[MS_CHUNK]; };
struct ext_tp { struct ext_hdr h; int pid; float pos[3]; };
struct ext_cmd { struct ext_hdr h; char text[200]; };
#pragma pack(pop)
typedef void (__cdecl *fn_setrank)(int side, float v);
typedef void (__cdecl *fn_invitem)(short pid, short idx, short *sid, short *cnt);
typedef int (__cdecl *fn_invcount)(short pid, short sid);
typedef void (__cdecl *fn_invadd)(short pid, short sid, unsigned short cnt, int flag);
typedef int (__cdecl *fn_lsmsave)(char *name);
typedef int (__cdecl *fn_gcon)(char *cmd);
typedef void (__cdecl *fn_ccon)(char *cmd);
typedef void (__fastcall *fn_relink)(void *self, void *edx);
static int g_admin_on, g_ms_on, g_rank_on, g_prof_on, g_save_on, g_inited15;
static BYTE *g_ms_save, *g_ms_load; static fn_v15 g_ms_target;
static fn_setrank g_setrank; static fn_invitem g_invitem; static fn_invcount g_invcount; static fn_invadd g_invadd, g_invrem;
typedef int (__cdecl *fn_msgout)(int, int, void *, void *);
static fn_msgout g_msgout; static float *g_frametime;
static void install_taxi(BYTE *g);
static fn_lsmsave g_lsm_body; static fn_gcon g_gamecon; static fn_ccon g_vitalcon; static fn_relink g_relink;
static BYTE g_msbuf[MS_MAX], g_msrx[MS_MAX], g_msgot[MS_MAX / MS_CHUNK + 1];
static DWORD g_ms_len, g_ms_ver, g_ms_sendoff, g_ms_rxver, g_ms_rxlen, g_ms_applied;
static CRITICAL_SECTION g_aq_cs; static char g_aq[32][256]; static volatile LONG g_aq_h, g_aq_t; static HANDLE g_acon_out;
static void admin_exec(char *line, int depth);
static void gui_push(const char *fmt, ...); static void gui_drawitem(DRAWITEMSTRUCT *d);
static void map_open(void); static void map_tp_start(float x, float z);
static void pinv_request(void); static void give_item(int sid, int cnt); static void find_item(const char *txt);
static void cars_list(const char *filter); static void car_bring(const char *arg); static int sid_is_car_papers(int sid);
static void ncar_cmd(const char *what, const char *arg);
static void newcar_list(const char *filter); static void newcar_cmd(const char *arg);
static void car_unlock(BYTE *c); static int host_bring_model(DWORD type, const char *model, const float *pos, float yaw);
static void spawn_list(const char *filter); static void spawn_cmd(const char *arg); static void car_borrow(int pid); static void car_return(void);

static char g_gl[1024][512]; static volatile LONG g_gl_h, g_gl_t; static int g_gui_on;   /* 0.16.12 admin menu output */
static void aprint(const char *fmt, ...)
{
    char b[1024]; va_list ap; DWORD w;
    va_start(ap, fmt); _vsnprintf(b, sizeof b - 2, fmt, ap); va_end(ap); b[sizeof b - 2] = 0;
    logf("admin: %s", b);
    if (g_gui_on && g_inited15) {
        EnterCriticalSection(&g_aq_cs);
        if (g_gl_h - g_gl_t >= 1024) g_gl_t++;
        strncpy(g_gl[g_gl_h % 1024], b, 511); g_gl[g_gl_h % 1024][511] = 0; g_gl_h++;
        LeaveCriticalSection(&g_aq_cs);
    }
    if (g_acon_out) { strcat(b, "\n"); WriteConsoleA(g_acon_out, b, (DWORD)strlen(b), &w, NULL); }
}

static void admin_push(const char *s)
{
    static int logs; int ok = 0;
    if (!g_inited15) { logf("admin: '%s' dropped - console not started yet", s); return; }
    EnterCriticalSection(&g_aq_cs);
    if (g_aq_h - g_aq_t < 32) { strncpy(g_aq[g_aq_h % 32], s, 255); g_aq[g_aq_h % 32][255] = 0; g_aq_h++; ok = 1; }
    LeaveCriticalSection(&g_aq_cs);
    if (logs++ < 200) logf("admin: queued '%s'%s", s, ok ? "" : " - QUEUE FULL, dropped");
}

static DWORD WINAPI admin_console_thread(LPVOID u)
{
    HANDLE in; char line[256]; DWORD n;
    AllocConsole();
    SetConsoleTitleA(*V.mode == 4 ? "Boiling Point co-op admin (guest)" : "Boiling Point co-op admin (host)");
    g_acon_out = GetStdHandle(STD_OUTPUT_HANDLE); in = GetStdHandle(STD_INPUT_HANDLE);
    aprint("co-op admin console. Type 'help'.");
    for (;;) {
        if (!ReadConsoleA(in, line, sizeof line - 1, &n, NULL)) { Sleep(200); continue; }
        line[n] = 0;
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (n) admin_push(line);
    }
}

/* ---- 0.16.12: admin menu window (admin_gui=1). Every button queues an admin command (run on the game
 * thread by admin_tick, like typed ones); what the commands print comes back through aprint's ring.
 * 0.16.13: dark theme, owner-drawn buttons and lists, header with live status (filled by admin_tick). ---- */
#pragma comment(lib, "gdi32.lib")
enum { G_PL = 1000, G_PLREF, G_GOTO, G_BRING, G_BRINGALL, G_X, G_Y, G_Z, G_TP, G_POS, G_MARK, G_BACK, G_UP,
       G_MONEY, G_MONEYB, G_HOURS, G_TIMEB, G_RANKB, G_FIND, G_FINDB, G_HOSTB, G_IT, G_CNT, G_GIVE,
       G_QUESTS, G_PSAVE, G_PLOAD, G_CMD, G_CMDB, G_OUT, G_SIDE, G_RVAL, G_RSET, G_EXPI, G_EXPV, G_EXPB, G_TOUGH, G_TOUGHB, G_TOUGHA, G_CARS, G_BRINGCAR, G_SPAWNL, G_SPAWN, G_BORROW, G_RETURN, G_MAP };
#define C_BG      RGB(24, 25, 31)
#define C_PANEL   RGB(36, 38, 48)
#define C_BORDER  RGB(54, 57, 74)
#define C_EDIT    RGB(46, 48, 60)
#define C_TEXT    RGB(230, 232, 240)
#define C_DIM     RGB(150, 155, 172)
#define C_LOG     RGB(16, 17, 21)
#define C_LOGTXT  RGB(140, 220, 160)
#define A_PLAYERS RGB(232, 102, 50)
#define A_TELE    RGB(63, 167, 214)
#define A_CHAR    RGB(242, 177, 52)
#define A_ITEMS   RGB(160, 112, 228)
#define A_CMD     RGB(92, 191, 122)
static HWND g_gw, g_gout, g_ghover;
static int g_gpl_fill, g_git_fill;
static HFONT g_f_ui, g_f_bold, g_f_title, g_f_big, g_f_mono;
static HBRUSH g_b_bg, g_b_panel, g_b_edit, g_b_log;
struct gui_panel { int x, y, w, h; COLORREF a; const char *t; };
static struct gui_panel g_panels[6]; static int g_npanels;
static int g_st_pid, g_st_money, g_st_players, g_st_ready; static float g_st_tough;   /* written by admin_tick on the game thread */
static COLORREF gui_mix(COLORREF c, COLORREF d, int pct)
{
    return RGB((GetRValue(c) * (100 - pct) + GetRValue(d) * pct) / 100, (GetGValue(c) * (100 - pct) + GetGValue(d) * pct) / 100,
               (GetBValue(c) * (100 - pct) + GetBValue(d) * pct) / 100);
}
static HWND gui_ctl(HWND p, const char *cls, const char *txt, DWORD st, int x, int y, int w, int h, int id, COLORREF accent)
{
    HWND c;
    if (!strcmp(cls, "BUTTON")) st |= BS_OWNERDRAW;
    if (!strcmp(cls, "EDIT")) st |= WS_BORDER;
    if (!strcmp(cls, "LISTBOX")) st |= LBS_OWNERDRAWFIXED | LBS_HASSTRINGS | LBS_NOINTEGRALHEIGHT | WS_BORDER;
    c = CreateWindowExA(0, cls, txt, WS_CHILD | WS_VISIBLE | st, x, y, w, h, p, (HMENU)(INT_PTR)id, GetModuleHandleA(NULL), NULL);
    SendMessageA(c, WM_SETFONT, (WPARAM)(id == G_OUT ? g_f_mono : g_f_ui), TRUE);
    SetWindowLongPtrA(c, GWLP_USERDATA, (LONG_PTR)accent);
    return c;
}
static void gui_panel(int x, int y, int w, int h, COLORREF a, const char *t)
{
    if (g_npanels < 6) { struct gui_panel *q = &g_panels[g_npanels++]; q->x = x; q->y = y; q->w = w; q->h = h; q->a = a; q->t = t; }
}
static void gui_label(HWND p, const char *t, int x, int y, int w) { HWND c = gui_ctl(p, "STATIC", t, 0, x, y + 4, w, 18, 0, 0); (void)c; }
static void gui_txt(int id, char *b, int n) { GetDlgItemTextA(g_gw, id, b, n); }
static int gui_sel_num(int id, const char *key)
{
    char b[300], *t; int i = (int)SendDlgItemMessageA(g_gw, id, LB_GETCURSEL, 0, 0);
    if (i < 0) return 0;
    SendDlgItemMessageA(g_gw, id, LB_GETTEXT, i, (LPARAM)b);
    t = strstr(b, key); return t ? atoi(t + strlen(key)) : 0;
}
static void gui_push(const char *fmt, ...)
{
    char b[256]; va_list ap; va_start(ap, fmt); _vsnprintf(b, sizeof b - 1, fmt, ap); va_end(ap); b[sizeof b - 1] = 0;
    admin_push(b);
}
static void gui_line(const char *l)
{
    int n = GetWindowTextLengthA(g_gout); char b[1100];
    if (n > 28000) { SendMessageA(g_gout, EM_SETSEL, 0, 14000); SendMessageA(g_gout, EM_REPLACESEL, 0, (LPARAM)""); n = GetWindowTextLengthA(g_gout); }
    sprintf(b, "%.1000s\r\n", l);
    SendMessageA(g_gout, EM_SETSEL, n, n); SendMessageA(g_gout, EM_REPLACESEL, 0, (LPARAM)b);
    if (g_gpl_fill && !strncmp(l, "pid ", 4)) SendDlgItemMessageA(g_gw, G_PL, LB_ADDSTRING, 0, (LPARAM)l);
    if (g_git_fill && (!strncmp(l, "  SID ", 6) || !strncmp(l, "  CAR ", 6) || !strncmp(l, "  SPAWN ", 8) || !strncmp(l, "  NEWCAR ", 9))) SendDlgItemMessageA(g_gw, G_IT, LB_ADDSTRING, 0, (LPARAM)(l + 2));
    if (!strncmp(l, "me (pid ", 8)) {
        float q[3]; const char *t = strstr(l, " at ");
        if (t && sscanf(t + 4, "%f %f %f", &q[0], &q[1], &q[2]) == 3) {
            char v[32]; sprintf(v, "%.0f", q[0]); SetDlgItemTextA(g_gw, G_X, v);
            sprintf(v, "%.0f", q[1]); SetDlgItemTextA(g_gw, G_Y, v); sprintf(v, "%.0f", q[2]); SetDlgItemTextA(g_gw, G_Z, v);
        }
    }
}
static void gui_rrect(HDC dc, RECT *r, COLORREF fill, COLORREF line, int rad)
{
    HBRUSH b = CreateSolidBrush(fill); HPEN p = CreatePen(PS_SOLID, 1, line);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
    RoundRect(dc, r->left, r->top, r->right, r->bottom, rad, rad);
    SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(b); DeleteObject(p);
}
static void gui_paint(HWND w)
{
    PAINTSTRUCT ps; HDC dc = BeginPaint(w, &ps); RECT r, cr; int i; char t[160];
    GetClientRect(w, &cr);
    FillRect(dc, &cr, g_b_bg);
    for (i = 0; i < cr.right; i += 4) {                  /* header: hot red -> orange */
        HBRUSH b = CreateSolidBrush(gui_mix(RGB(120, 22, 26), RGB(232, 110, 40), i * 100 / cr.right));
        SetRect(&r, i, 0, i + 4, 58); FillRect(dc, &r, b); DeleteObject(b);
    }
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, g_f_big); SetTextColor(dc, RGB(255, 255, 255));
    TextOutA(dc, 16, 8, "BOILING POINT  CO-OP", 20);
    SelectObject(dc, g_f_ui); SetTextColor(dc, RGB(255, 222, 200));
    TextOutA(dc, 18, 36, "admin menu", 10);
    SetRect(&r, 100, 35, 160, 53);
    gui_rrect(dc, &r, *V.mode == 4 ? RGB(40, 120, 190) : RGB(40, 150, 80), RGB(255, 255, 255), 10);
    SelectObject(dc, g_f_bold); SetTextColor(dc, RGB(255, 255, 255));
    DrawTextA(dc, *V.mode == 4 ? "GUEST" : "HOST", -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (g_st_ready && g_st_tough > 0) sprintf(t, "pid %d    $ %d    %d player%s    enemies x%.1f", g_st_pid, g_st_money, g_st_players, g_st_players == 1 ? "" : "s", g_st_tough);
    else if (g_st_ready) sprintf(t, "pid %d    $ %d    %d player%s", g_st_pid, g_st_money, g_st_players, g_st_players == 1 ? "" : "s");
    else strcpy(t, "waiting for the world to load...");
    SelectObject(dc, g_f_title); SetTextColor(dc, RGB(255, 255, 255));
    SetRect(&r, 300, 0, cr.right - 16, 58); DrawTextA(dc, t, -1, &r, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    for (i = 0; i < g_npanels; i++) {
        struct gui_panel *q = &g_panels[i]; RECT a; HBRUSH b;
        SetRect(&r, q->x, q->y, q->x + q->w, q->y + q->h); gui_rrect(dc, &r, C_PANEL, C_BORDER, 10);
        SetRect(&a, q->x + 10, q->y + 9, q->x + 14, q->y + 23); b = CreateSolidBrush(q->a); FillRect(dc, &a, b); DeleteObject(b);
        SelectObject(dc, g_f_title); SetTextColor(dc, q->a);
        TextOutA(dc, q->x + 20, q->y + 7, q->t, (int)strlen(q->t));
    }
    EndPaint(w, &ps);
}
static void gui_drawitem(DRAWITEMSTRUCT *d)
{
    COLORREF a = (COLORREF)GetWindowLongPtrA(d->hwndItem, GWLP_USERDATA), f; char t[300]; RECT r = d->rcItem;
    if (d->CtlType == ODT_BUTTON) {
        int down = (d->itemState & ODS_SELECTED) != 0, hot = d->hwndItem == g_ghover;
        FillRect(d->hDC, &r, g_b_panel);
        f = down ? gui_mix(a, RGB(0, 0, 0), 35) : hot ? gui_mix(a, RGB(255, 255, 255), 18) : gui_mix(a, C_PANEL, 18);
        gui_rrect(d->hDC, &r, f, hot ? RGB(255, 255, 255) : gui_mix(a, RGB(0, 0, 0), 25), 8);
        GetWindowTextA(d->hwndItem, t, sizeof t);
        SetBkMode(d->hDC, TRANSPARENT); SetTextColor(d->hDC, (GetRValue(a) * 3 + GetGValue(a) * 6 + GetBValue(a)) / 10 > 150 && !down ? RGB(30, 24, 10) : RGB(255, 255, 255)); SelectObject(d->hDC, g_f_bold);
        if (down) OffsetRect(&r, 1, 1);
        DrawTextA(d->hDC, t, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else if (d->CtlType == ODT_LISTBOX) {
        int sel = (d->itemState & ODS_SELECTED) != 0;
        HBRUSH b = CreateSolidBrush(sel ? gui_mix(a, C_EDIT, 35) : ((int)d->itemID % 2 ? C_EDIT : gui_mix(C_EDIT, C_PANEL, 50)));
        FillRect(d->hDC, &r, b); DeleteObject(b);
        if ((int)d->itemID < 0) return;
        if (sel) { RECT s = r; s.right = s.left + 3; b = CreateSolidBrush(a); FillRect(d->hDC, &s, b); DeleteObject(b); }
        SendMessageA(d->hwndItem, LB_GETTEXT, d->itemID, (LPARAM)t);
        SetBkMode(d->hDC, TRANSPARENT); SelectObject(d->hDC, sel ? g_f_bold : g_f_ui);
        SetTextColor(d->hDC, strstr(t, "(me)") ? A_CHAR : sel ? RGB(255, 255, 255) : C_TEXT);
        r.left += 8; DrawTextA(d->hDC, t, -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
}
static LRESULT CALLBACK gui_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    char a[200], b[64], c[64]; int id = LOWORD(wp), k;
    switch (m) {
    case WM_TIMER: {
        static int st_pid = -1, st_money = -1, st_pl = -1, st_ready = -1; POINT pt; HWND h;
        for (;;) {
            char l[1024]; int got = 0;
            EnterCriticalSection(&g_aq_cs);
            if (g_gl_t != g_gl_h) { strcpy(l, g_gl[g_gl_t % 1024]); g_gl_t++; got = 1; }
            LeaveCriticalSection(&g_aq_cs);
            if (!got) break;
            gui_line(l);
        }
        GetCursorPos(&pt); h = WindowFromPoint(pt);
        if (h && GetParent(h) != w) h = NULL;
        if (h) { char cls[16]; GetClassNameA(h, cls, sizeof cls); if (_stricmp(cls, "Button")) h = NULL; }
        if (h != g_ghover) { HWND o = g_ghover; g_ghover = h; if (o) InvalidateRect(o, NULL, FALSE); if (h) InvalidateRect(h, NULL, FALSE); }
        static float st_t = -1;
        if (st_pid != g_st_pid || st_money != g_st_money || st_pl != g_st_players || st_ready != g_st_ready || st_t != g_st_tough) {
            RECT r; st_t = g_st_tough; st_pid = g_st_pid; st_money = g_st_money; st_pl = g_st_players; st_ready = g_st_ready;
            GetClientRect(w, &r); r.bottom = 58; InvalidateRect(w, &r, FALSE);
        }
        return 0; }
    case WM_PAINT: gui_paint(w); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_DRAWITEM: gui_drawitem((DRAWITEMSTRUCT *)lp); return TRUE;
    case WM_MEASUREITEM: ((MEASUREITEMSTRUCT *)lp)->itemHeight = 20; return TRUE;
    case WM_CTLCOLORSTATIC:
        if ((HWND)lp == g_gout) { SetTextColor((HDC)wp, C_LOGTXT); SetBkColor((HDC)wp, C_LOG); return (LRESULT)g_b_log; }
        SetTextColor((HDC)wp, C_DIM); SetBkColor((HDC)wp, C_PANEL); return (LRESULT)g_b_panel;
    case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX:
        SetTextColor((HDC)wp, C_TEXT); SetBkColor((HDC)wp, C_EDIT); return (LRESULT)g_b_edit;
    case WM_CLOSE: ShowWindow(w, SW_MINIMIZE); return 0;
    case WM_COMMAND: break;
    default: return DefWindowProcA(w, m, wp, lp);
    }
    if (HIWORD(wp) == LBN_DBLCLK && id == G_PL) { k = gui_sel_num(G_PL, "pid "); if (k) gui_push("goto %d", k); return 0; }
    if (HIWORD(wp) == LBN_DBLCLK && id == G_IT) {
        { char t2[300]; int i2 = (int)SendDlgItemMessageA(w, G_IT, LB_GETCURSEL, 0, 0); t2[0] = 0;
          if (i2 >= 0) SendDlgItemMessageA(w, G_IT, LB_GETTEXT, i2, (LPARAM)t2);
          if (!strncmp(t2, "SPAWN ", 6)) { gui_push("spawn %d", atoi(t2 + 6)); return 0; } }
        k = gui_sel_num(G_IT, "NEWCAR "); if (k) { gui_push("newcar %d", k); return 0; }
        k = gui_sel_num(G_IT, "CAR "); if (k) { gui_push("bringcar %d", k); return 0; }
        k = gui_sel_num(G_IT, "SID "); gui_txt(G_CNT, b, 16); if (k) gui_push("give %d %d", k, atoi(b) > 0 ? atoi(b) : 1); return 0; }
    if (HIWORD(wp) != BN_CLICKED) return DefWindowProcA(w, m, wp, lp);
    switch (id) {
    case G_PLREF: SendDlgItemMessageA(w, G_PL, LB_RESETCONTENT, 0, 0); g_gpl_fill = 1; admin_push("players"); break;
    case G_GOTO: k = gui_sel_num(G_PL, "pid "); if (k) gui_push("goto %d", k); else admin_push("goto"); break;
    case G_BRING: k = gui_sel_num(G_PL, "pid "); if (k) gui_push("bring %d", k); else aprint("pick a player in the list first"); break;
    case G_BRINGALL: admin_push("bring all"); break;
    case G_TP: gui_txt(G_X, a, 32); gui_txt(G_Y, b, 32); gui_txt(G_Z, c, 32); gui_push("tp %s %s %s", a, b, c); break;
    case G_POS: admin_push("pos"); break;
    case G_MARK: admin_push("mark"); break;
    case G_BACK: admin_push("back"); break;
    case G_UP: admin_push("up"); break;
    case G_MONEYB: gui_txt(G_MONEY, a, 32); gui_push("money %d", atoi(a)); break;
    case G_TIMEB: gui_txt(G_HOURS, a, 32); gui_push("time %s", a[0] ? a : "1"); break;
    case G_RANKB: admin_push("rank"); break;
    case G_RSET: gui_txt(G_SIDE, a, 16); gui_txt(G_RVAL, b, 32); if (a[0] && b[0]) gui_push("rank %d %s", atoi(a), b); break;
    case G_EXPB: gui_txt(G_EXPI, a, 16); gui_txt(G_EXPV, b, 32); if (a[0] && b[0]) gui_push("exp %d %s", atoi(a), b); break;
    case G_FINDB: SendDlgItemMessageA(w, G_IT, LB_RESETCONTENT, 0, 0); g_git_fill = 1; gui_txt(G_FIND, a, 120); gui_push("finditem %s", a); break;
    case G_HOSTB: SendDlgItemMessageA(w, G_IT, LB_RESETCONTENT, 0, 0); g_git_fill = 1; admin_push("hostitems"); break;
    case G_SPAWNL: SendDlgItemMessageA(w, G_IT, LB_RESETCONTENT, 0, 0); g_git_fill = 1; gui_txt(G_FIND, a, 120); gui_push("spawnlist %s", a); break;
    case G_SPAWN: { char t2[300]; int i2 = (int)SendDlgItemMessageA(w, G_IT, LB_GETCURSEL, 0, 0);
            t2[0] = 0; if (i2 >= 0) SendDlgItemMessageA(w, G_IT, LB_GETTEXT, i2, (LPARAM)t2);
            if (!strncmp(t2, "SPAWN ", 6)) gui_push("spawn %d", atoi(t2 + 6)); else aprint("press 'Spawn list' and pick something first"); } break;
    case G_BORROW: admin_push("borrow"); break;
    case G_RETURN: admin_push("returncar"); break;
    case G_CARS: SendDlgItemMessageA(w, G_IT, LB_RESETCONTENT, 0, 0); g_git_fill = 1; gui_txt(G_FIND, a, 120); gui_push("newcars %s", a); break;
    case G_BRINGCAR: k = gui_sel_num(G_IT, "NEWCAR "); if (k) gui_push("newcar %d", k);
        else { k = gui_sel_num(G_IT, "CAR "); if (k) gui_push("bringcar %d", k); else aprint("press 'All vehicles' and pick one first"); } break;
    case G_GIVE: k = gui_sel_num(G_IT, "SID "); gui_txt(G_CNT, b, 16);
        if (k) gui_push("give %d %d", k, atoi(b) > 0 ? atoi(b) : 1); else aprint("pick an item in the list first (Find or Host has)"); break;
    case G_TOUGHB: gui_txt(G_TOUGH, a, 32); if (a[0]) gui_push("toughness %s", a); break;
    case G_TOUGHA: admin_push("toughness auto"); break;
    case G_QUESTS: admin_push("quests"); break;
    case G_PSAVE: admin_push("profile save"); break;
    case G_PLOAD: admin_push("profile load"); break;
    case G_CMDB: gui_txt(G_CMD, a, 190); if (a[0]) { admin_push(a); SetDlgItemTextA(w, G_CMD, ""); } break;
    case G_MAP: map_open(); break;
    }
    return 0;
}
/* ---- 0.16.22: world map window (admin menu "World map"). The world is a 64 x 56 grid of 200 m cells
 * (vital: smid = row*128 + col + 1, wldGetSmOrigin(smid) = cell centre). map\WORLD.MAP lists every cell's
 * tile type (mapdata\list.ini -> mapdata\<tile>.bmp, the level editor's tile pictures) and rotation, then the
 * named places. The picture is put together once from those tiles; players are drawn on it live.
 * Double-click = teleport there (safe landing: held in the air until that map part is loaded, then put on the
 * ground found by wldTraceSegment). Right-drag = move, wheel = zoom. ---- */
#define MAP_COLS 64
#define MAP_ROWS 56
#define MAP_TS 32
static HDC g_map_dc; static HBITMAP g_map_bm; static int g_map_ok; static HWND g_mapw, g_map_list;
struct map_loc { int cell; char name[64]; };
static struct map_loc g_mloc[160]; static int g_nmloc;
static short g_mtype[MAP_COLS * MAP_ROWS];
static volatile float g_map_S, g_map_offx, g_map_offz; static volatile int g_map_cal;   /* set on the game thread */
struct map_dot { float x, z; int pid, kind; };                  /* kind 0 me, 1 other player, 2 car */
static struct map_dot g_mdot[96]; static volatile int g_nmdot;
static float g_mzoom = 0.0f, g_mpx, g_mpy; static int g_mdrag, g_mdx, g_mdy, g_mhavepick; static float g_mpick[2];
static char g_mstatus[200];
enum { M_LIST = 3000, M_GO, M_ME, M_FIT };
static void map_build(void)
{
    char dir[MAX_PATH], path[MAX_PATH], key[32], bmp[64], *s; BYTE *d = NULL; DWORD n = 0, i, cnt, st; HANDLE f; HDC sdc;
    static char tname_[200][40]; static HBITMAP tb[200]; static int tried[200];
    BITMAPINFO bi; void *bits; HBRUSH empty, filler;
    strcpy(dir, g_ini); s = strrchr(dir, '\\'); if (s) s[1] = 0; else dir[0] = 0;
    sprintf(path, "%smap\\WORLD.MAP", dir);
    f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) { strcpy(g_mstatus, "map\\WORLD.MAP not found"); return; }
    n = GetFileSize(f, NULL); d = (BYTE *)malloc(n + 1);
    if (!d || !ReadFile(f, d, n, &i, NULL) || i != n) { CloseHandle(f); free(d); return; }
    CloseHandle(f);
    memset(&bi, 0, sizeof bi); bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = MAP_COLS * MAP_TS; bi.bmiHeader.biHeight = -MAP_ROWS * MAP_TS;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 24;
    sdc = GetDC(NULL); g_map_dc = CreateCompatibleDC(sdc);
    g_map_bm = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0); ReleaseDC(NULL, sdc);
    if (!g_map_bm) { free(d); return; }
    SelectObject(g_map_dc, g_map_bm);
    { RECT r; SetRect(&r, 0, 0, MAP_COLS * MAP_TS, MAP_ROWS * MAP_TS); empty = CreateSolidBrush(RGB(14, 16, 20)); FillRect(g_map_dc, &r, empty); }
    filler = CreateSolidBrush(RGB(46, 66, 38));
    SetStretchBltMode(g_map_dc, HALFTONE);
    cnt = n >= 4 ? *(DWORD *)d : 0; if (4 + cnt * 6 > n) cnt = 0;
    sprintf(path, "%smapdata\\list.ini", dir);
    for (i = 0; i < cnt; i++) {
        WORD cell = *(WORD *)(d + 4 + i * 6), type = *(WORD *)(d + 6 + i * 6), rot = *(WORD *)(d + 8 + i * 6);
        int col = (cell - 1) & 127, row = (cell - 1) >> 7, x = col * MAP_TS, y = row * MAP_TS, k = rot & 3; POINT pt[3]; HDC tdc; BITMAP bm;
        if (cell < 1 || col >= MAP_COLS || row >= MAP_ROWS) continue;
        g_mtype[row * MAP_COLS + col] = (short)type;
        if (type >= 200) continue;
        if (!tried[type]) {
            tried[type] = 1;
            sprintf(key, "bmpname%d", type); GetPrivateProfileStringA("common", key, "", bmp, sizeof bmp, path);
            sprintf(key, "name%d", type); GetPrivateProfileStringA("common", key, "", tname_[type], sizeof tname_[type], path);
            if (!_stricmp(bmp, "test.bmp")) strcpy(bmp, "forest.bmp");        /* placeholder picture in the editor's list */
            if (bmp[0]) { char p2[MAX_PATH]; sprintf(p2, "%smapdata\\%s", dir, bmp); tb[type] = (HBITMAP)LoadImageA(NULL, p2, IMAGE_BITMAP, 0, 0, LR_LOADFROMFILE); }
        }
        if (!tb[type]) { RECT r; SetRect(&r, x, y, x + MAP_TS, y + MAP_TS); FillRect(g_map_dc, &r, filler); continue; }
        tdc = CreateCompatibleDC(g_map_dc); SelectObject(tdc, tb[type]); GetObject(tb[type], sizeof bm, &bm);
        /* rotation k * 90 degrees clockwise: where the picture's top-left, top-right and bottom-left corners go */
        if (k == 0) { pt[0].x = x; pt[0].y = y; pt[1].x = x + MAP_TS; pt[1].y = y; pt[2].x = x; pt[2].y = y + MAP_TS; }
        else if (k == 1) { pt[0].x = x + MAP_TS; pt[0].y = y; pt[1].x = x + MAP_TS; pt[1].y = y + MAP_TS; pt[2].x = x; pt[2].y = y; }
        else if (k == 2) { pt[0].x = x + MAP_TS; pt[0].y = y + MAP_TS; pt[1].x = x; pt[1].y = y + MAP_TS; pt[2].x = x + MAP_TS; pt[2].y = y; }
        else { pt[0].x = x; pt[0].y = y + MAP_TS; pt[1].x = x; pt[1].y = y; pt[2].x = x + MAP_TS; pt[2].y = y + MAP_TS; }
        if (bm.bmWidth == MAP_TS && k == 0) BitBlt(g_map_dc, x, y, MAP_TS, MAP_TS, tdc, 0, 0, SRCCOPY);
        else {
            HDC sc = CreateCompatibleDC(g_map_dc); HBITMAP sb = CreateCompatibleBitmap(g_map_dc, MAP_TS, MAP_TS);
            SelectObject(sc, sb); SetStretchBltMode(sc, HALFTONE);
            StretchBlt(sc, 0, 0, MAP_TS, MAP_TS, tdc, 0, 0, bm.bmWidth, bm.bmHeight, SRCCOPY);
            PlgBlt(g_map_dc, pt, sc, 0, 0, MAP_TS, MAP_TS, NULL, 0, 0);
            DeleteDC(sc); DeleteObject(sb);
        }
        DeleteDC(tdc);
    }
    /* named places: [dword 1][dword cell][byte len][name] after the cell list */
    st = 4 + cnt * 6; g_nmloc = 0;
    for (i = st + 8; i + 1 < n && g_nmloc < 160; ) {
        DWORD L = d[i], cell, k2, ok = 1;
        if (L >= 3 && L <= 63 && i + 1 + L <= n && *(DWORD *)(d + i - 8) == 1) {
            cell = *(DWORD *)(d + i - 4);
            for (k2 = 0; k2 < L; k2++) if (d[i + 1 + k2] < 32 || d[i + 1 + k2] > 126) { ok = 0; break; }
            if (ok && cell >= 1 && cell <= 7168) {
                char nm[64]; memcpy(nm, d + i + 1, L); nm[L] = 0;
                if (nm[0] >= 'A' && nm[0] <= 'Z' && !strstr(nm, " for ") && !strchr(nm, '_')) { g_mloc[g_nmloc].cell = (int)cell; strcpy(g_mloc[g_nmloc].name, nm); g_nmloc++; }
                i += 1 + L; continue;
            }
        }
        i++;
    }
    DeleteObject(empty); DeleteObject(filler); free(d);
    g_map_ok = 1;
}
/* composite picture pixel <-> absolute world position (needs the game-thread calibration) */
static int map_px_to_world(float px, float py, float *x, float *z)
{
    if (!g_map_cal) return 0;
    *x = g_map_offx + (px / MAP_TS - 0.5f) * g_map_S; *z = g_map_offz + (py / MAP_TS - 0.5f) * g_map_S; return 1;
}
static int map_world_to_px(float x, float z, float *px, float *py)
{
    if (!g_map_cal || g_map_S <= 0) return 0;
    *px = ((x - g_map_offx) / g_map_S + 0.5f) * MAP_TS; *py = ((z - g_map_offz) / g_map_S + 0.5f) * MAP_TS; return 1;
}
static void map_view_rect(HWND w, RECT *v) { GetClientRect(w, v); v->right -= 230; v->bottom -= 26; }
static void map_fit(HWND w)
{
    RECT v; map_view_rect(w, &v);
    g_mzoom = (float)(v.right) / (MAP_COLS * MAP_TS); if ((float)v.bottom / (MAP_ROWS * MAP_TS) < g_mzoom) g_mzoom = (float)v.bottom / (MAP_ROWS * MAP_TS);
    g_mpx = 0; g_mpy = 0;
}
static void map_center(HWND w, float px, float py)
{
    RECT v; map_view_rect(w, &v);
    g_mpx = px - v.right / 2.0f / g_mzoom; g_mpy = py - v.bottom / 2.0f / g_mzoom;
}
static void map_paint(HWND w)
{
    PAINTSTRUCT ps; HDC dc = BeginPaint(w, &ps), mdc; HBITMAP mb; RECT v, cr, used[160]; int i, nused = 0; HBRUSH bg;
    GetClientRect(w, &cr); map_view_rect(w, &v);
    mdc = CreateCompatibleDC(dc); mb = CreateCompatibleBitmap(dc, cr.right, cr.bottom); SelectObject(mdc, mb);
    bg = CreateSolidBrush(C_BG); FillRect(mdc, &cr, bg); DeleteObject(bg);
    if (g_map_ok) {
        SetStretchBltMode(mdc, g_mzoom < 1.0f ? HALFTONE : COLORONCOLOR); SetBrushOrgEx(mdc, 0, 0, NULL);
        StretchBlt(mdc, (int)(-g_mpx * g_mzoom), (int)(-g_mpy * g_mzoom), (int)(MAP_COLS * MAP_TS * g_mzoom), (int)(MAP_ROWS * MAP_TS * g_mzoom),
                   g_map_dc, 0, 0, MAP_COLS * MAP_TS, MAP_ROWS * MAP_TS, SRCCOPY);
        SetBkMode(mdc, TRANSPARENT); SelectObject(mdc, g_f_bold);
        for (i = 0; i < g_nmloc; i++) {               /* place names, skipping ones that would overlap */
            int col = (g_mloc[i].cell - 1) & 127, row = (g_mloc[i].cell - 1) >> 7, k, hit = 0; SIZE sz; RECT r;
            int x = (int)(((col + 0.5f) * MAP_TS - g_mpx) * g_mzoom), y = (int)(((row + 0.5f) * MAP_TS - g_mpy) * g_mzoom);
            if (x < 0 || y < 0 || x > v.right || y > v.bottom) continue;
            GetTextExtentPoint32A(mdc, g_mloc[i].name, (int)strlen(g_mloc[i].name), &sz);
            SetRect(&r, x - sz.cx / 2 - 2, y - sz.cy / 2, x + sz.cx / 2 + 2, y + sz.cy / 2);
            for (k = 0; k < nused; k++) { RECT t; if (IntersectRect(&t, &r, &used[k])) { hit = 1; break; } }
            if (hit) continue;
            used[nused++] = r;
            SetTextColor(mdc, RGB(0, 0, 0)); TextOutA(mdc, r.left + 3, r.top + 1, g_mloc[i].name, (int)strlen(g_mloc[i].name));
            SetTextColor(mdc, RGB(255, 236, 140)); TextOutA(mdc, r.left + 2, r.top, g_mloc[i].name, (int)strlen(g_mloc[i].name));
        }
        for (i = 0; i < g_nmdot; i++) {               /* cars, then players on top */
            float px, py; int x, y, rad; HBRUSH b; HPEN p; HGDIOBJ ob, op; struct map_dot q = g_mdot[i];
            if (!map_world_to_px(q.x, q.z, &px, &py)) break;
            x = (int)((px - g_mpx) * g_mzoom); y = (int)((py - g_mpy) * g_mzoom);
            if (x < -10 || y < -10 || x > v.right + 10 || y > v.bottom + 10) continue;
            rad = q.kind == 2 ? 3 : 6;
            b = CreateSolidBrush(q.kind == 0 ? RGB(255, 60, 60) : q.kind == 1 ? RGB(70, 170, 255) : RGB(220, 220, 220));
            p = CreatePen(PS_SOLID, 2, RGB(0, 0, 0)); ob = SelectObject(mdc, b); op = SelectObject(mdc, p);
            Ellipse(mdc, x - rad, y - rad, x + rad, y + rad);
            SelectObject(mdc, ob); SelectObject(mdc, op); DeleteObject(b); DeleteObject(p);
            if (q.kind < 2) { char t[24]; sprintf(t, q.kind == 0 ? "me" : "pid %d", q.pid); SetTextColor(mdc, RGB(255, 255, 255)); TextOutA(mdc, x + 8, y - 8, t, (int)strlen(t)); }
        }
        if (g_mhavepick) {
            float px, py; if (map_world_to_px(g_mpick[0], g_mpick[1], &px, &py)) {
                int x = (int)((px - g_mpx) * g_mzoom), y = (int)((py - g_mpy) * g_mzoom); HPEN p = CreatePen(PS_SOLID, 2, RGB(255, 255, 0)); HGDIOBJ op = SelectObject(mdc, p);
                MoveToEx(mdc, x - 9, y, NULL); LineTo(mdc, x + 10, y); MoveToEx(mdc, x, y - 9, NULL); LineTo(mdc, x, y + 10);
                SelectObject(mdc, op); DeleteObject(p); }
        }
    } else { SetTextColor(mdc, C_TEXT); SetBkMode(mdc, TRANSPARENT); TextOutA(mdc, 20, 20, g_mstatus[0] ? g_mstatus : "map not loaded", (int)strlen(g_mstatus[0] ? g_mstatus : "map not loaded")); }
    {   RECT s; SetRect(&s, 0, cr.bottom - 26, cr.right - 230, cr.bottom); bg = CreateSolidBrush(C_PANEL); FillRect(mdc, &s, bg); DeleteObject(bg);
        SelectObject(mdc, g_f_ui); SetTextColor(mdc, C_TEXT); SetBkMode(mdc, TRANSPARENT); s.left += 8;
        DrawTextA(mdc, g_mstatus, -1, &s, DT_LEFT | DT_VCENTER | DT_SINGLELINE); }
    BitBlt(dc, 0, 0, cr.right, cr.bottom, mdc, 0, 0, SRCCOPY);
    DeleteDC(mdc); DeleteObject(mb);
    EndPaint(w, &ps);
}
static void map_status_at(HWND w, int mx, int my)
{
    float px = mx / g_mzoom + g_mpx, py = my / g_mzoom + g_mpy, x, z; int col = (int)(px / MAP_TS), row = (int)(py / MAP_TS), i, best = -1; float bd = 1e30f;
    if (col < 0 || row < 0 || col >= MAP_COLS || row >= MAP_ROWS) { g_mstatus[0] = 0; return; }
    for (i = 0; i < g_nmloc; i++) { float dc = (float)(((g_mloc[i].cell - 1) & 127) - col), dr = (float)(((g_mloc[i].cell - 1) >> 7) - row), dd = dc * dc + dr * dr; if (dd < bd) { bd = dd; best = i; } }
    if (map_px_to_world(px, py, &x, &z)) sprintf(g_mstatus, "X %.0f  Z %.0f   cell %d,%d%s%s   (double-click = teleport, right-drag = move, wheel = zoom)", x, z, col, row, best >= 0 && bd < 9 ? "  near " : "", best >= 0 && bd < 9 ? g_mloc[best].name : "");
    else sprintf(g_mstatus, "cell %d,%d - waiting for the game world to load (no coordinates yet)", col, row);
}
static LRESULT CALLBACK map_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    RECT v; int mx = (short)LOWORD(lp), my = (short)HIWORD(lp);
    switch (m) {
    case WM_PAINT: map_paint(w); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_TIMER: { RECT r; map_view_rect(w, &r); InvalidateRect(w, &r, FALSE); return 0; }
    case WM_SIZE: { RECT c; GetClientRect(w, &c); if (g_map_list) MoveWindow(g_map_list, c.right - 222, 8, 214, c.bottom - 120, TRUE);
        if (GetDlgItem(w, M_GO)) { MoveWindow(GetDlgItem(w, M_GO), c.right - 222, c.bottom - 104, 214, 28, TRUE); MoveWindow(GetDlgItem(w, M_ME), c.right - 222, c.bottom - 70, 104, 28, TRUE); MoveWindow(GetDlgItem(w, M_FIT), c.right - 112, c.bottom - 70, 104, 28, TRUE); }
        InvalidateRect(w, NULL, FALSE); return 0; }
    case WM_MOUSEWHEEL: {
        POINT pt; float px, py, z0 = g_mzoom; pt.x = mx; pt.y = my; ScreenToClient(w, &pt);
        px = pt.x / g_mzoom + g_mpx; py = pt.y / g_mzoom + g_mpy;
        g_mzoom *= (short)HIWORD(wp) > 0 ? 1.25f : 0.8f; if (g_mzoom < 0.1f) g_mzoom = 0.1f; if (g_mzoom > 6.0f) g_mzoom = 6.0f;
        if (g_mzoom != z0) { g_mpx = px - pt.x / g_mzoom; g_mpy = py - pt.y / g_mzoom; }
        map_view_rect(w, &v); InvalidateRect(w, &v, FALSE); return 0; }
    case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: g_mdrag = 1; g_mdx = mx; g_mdy = my; SetCapture(w); return 0;
    case WM_RBUTTONUP: case WM_MBUTTONUP: g_mdrag = 0; ReleaseCapture(); return 0;
    case WM_MOUSEMOVE:
        if (g_mdrag) { g_mpx -= (mx - g_mdx) / g_mzoom; g_mpy -= (my - g_mdy) / g_mzoom; g_mdx = mx; g_mdy = my; }
        map_status_at(w, mx, my); map_view_rect(w, &v); InvalidateRect(w, NULL, FALSE); return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
        float x, z; map_view_rect(w, &v); if (mx > v.right || my > v.bottom) return 0;
        if (map_px_to_world(mx / g_mzoom + g_mpx, my / g_mzoom + g_mpy, &x, &z)) {
            g_mpick[0] = x; g_mpick[1] = z; g_mhavepick = 1;
            if (m == WM_LBUTTONDBLCLK) gui_push("maptp %.0f %.0f", x, z);
        }
        InvalidateRect(w, &v, FALSE); return 0; }
    case WM_COMMAND:
        if (LOWORD(wp) == M_FIT) { map_fit(w); InvalidateRect(w, NULL, FALSE); }
        else if (LOWORD(wp) == M_ME) { int i; for (i = 0; i < g_nmdot; i++) if (g_mdot[i].kind == 0) { float px, py; if (map_world_to_px(g_mdot[i].x, g_mdot[i].z, &px, &py)) { if (g_mzoom < 1.0f) g_mzoom = 1.0f; map_center(w, px, py); } } InvalidateRect(w, NULL, FALSE); }
        else if ((LOWORD(wp) == M_GO && HIWORD(wp) == BN_CLICKED) || (LOWORD(wp) == M_LIST && HIWORD(wp) == LBN_DBLCLK) || (LOWORD(wp) == M_LIST && HIWORD(wp) == LBN_SELCHANGE)) {
            int s = (int)SendMessageA(g_map_list, LB_GETCURSEL, 0, 0), k; float x, z;
            if (s < 0) return 0;
            k = (int)SendMessageA(g_map_list, LB_GETITEMDATA, s, 0);
            if (k < 0 || k >= g_nmloc) return 0;
            {   int col = (g_mloc[k].cell - 1) & 127, row = (g_mloc[k].cell - 1) >> 7; float px = (col + 0.5f) * MAP_TS, py = (row + 0.5f) * MAP_TS;
                if (g_mzoom < 1.0f) g_mzoom = 1.0f; map_center(w, px, py);
                if (HIWORD(wp) != LBN_SELCHANGE && map_px_to_world(px, py, &x, &z)) gui_push("maptp %.0f %.0f", x, z); }
            InvalidateRect(w, NULL, FALSE);
        }
        return 0;
    case WM_DRAWITEM: gui_drawitem((DRAWITEMSTRUCT *)lp); return TRUE;
    case WM_MEASUREITEM: ((MEASUREITEMSTRUCT *)lp)->itemHeight = 20; return TRUE;
    case WM_CTLCOLORLISTBOX: SetTextColor((HDC)wp, C_TEXT); SetBkColor((HDC)wp, C_EDIT); return (LRESULT)g_b_edit;
    case WM_CLOSE: ShowWindow(w, SW_HIDE); return 0;
    }
    return DefWindowProcA(w, m, wp, lp);
}
static int map_loc_cmp(const void *a, const void *b) { return _stricmp(((const struct map_loc *)a)->name, ((const struct map_loc *)b)->name); }
static void map_open(void)
{
    WNDCLASSA wc; int i; HWND b;
    if (g_mapw) { ShowWindow(g_mapw, SW_SHOW); SetForegroundWindow(g_mapw); return; }
    if (!g_map_ok) map_build();
    if (g_nmloc > 1) qsort(g_mloc, g_nmloc, sizeof g_mloc[0], map_loc_cmp);
    memset(&wc, 0, sizeof wc); wc.lpfnWndProc = map_proc; wc.hInstance = GetModuleHandleA(NULL); wc.style = CS_DBLCLKS;
    wc.hbrBackground = g_b_bg; wc.lpszClassName = "bpcoop_map"; wc.hCursor = LoadCursor(NULL, IDC_CROSS);
    RegisterClassA(&wc);
    g_mapw = CreateWindowExA(0, "bpcoop_map", "Boiling Point co-op - world map", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                             80, 60, 1180, 860, NULL, NULL, wc.hInstance, NULL);
    g_map_list = gui_ctl(g_mapw, "LISTBOX", "", WS_VSCROLL | LBS_NOTIFY, 950, 8, 214, 700, M_LIST, A_TELE);
    for (i = 0; i < g_nmloc; i++) { int ix = (int)SendMessageA(g_map_list, LB_ADDSTRING, 0, (LPARAM)g_mloc[i].name); SendMessageA(g_map_list, LB_SETITEMDATA, ix, i); }
    b = gui_ctl(g_mapw, "BUTTON", "Teleport to selected place", 0, 950, 720, 214, 28, M_GO, A_TELE); (void)b;
    gui_ctl(g_mapw, "BUTTON", "Find me", 0, 950, 754, 104, 28, M_ME, A_PLAYERS);
    gui_ctl(g_mapw, "BUTTON", "Whole map", 0, 1060, 754, 104, 28, M_FIT, A_CMD);
    map_fit(g_mapw);
    strcpy(g_mstatus, g_map_ok ? "Double-click the map to teleport there. Right-drag to move, mouse wheel to zoom." : g_mstatus);
    ShowWindow(g_mapw, SW_SHOW); SetTimer(g_mapw, 1, 500, NULL);
    { RECT c; GetClientRect(g_mapw, &c); SendMessageA(g_mapw, WM_SIZE, 0, MAKELPARAM(c.right, c.bottom)); }
}
static HFONT gui_font(int h, int weight, const char *face)
{
    return CreateFontA(-h, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
}
static DWORD WINAPI admin_gui_thread(LPVOID u)
{
    WNDCLASSA wc; MSG msg; HWND w; char t[80]; RECT wr; int X = 12, R = 364, W = 336, RW = 334, y0 = 70, y1, y2, y3;
    g_f_ui = gui_font(13, FW_NORMAL, "Segoe UI"); g_f_bold = gui_font(13, FW_SEMIBOLD, "Segoe UI");
    g_f_title = gui_font(15, FW_BOLD, "Segoe UI"); g_f_big = gui_font(24, FW_HEAVY, "Segoe UI"); g_f_mono = gui_font(13, FW_NORMAL, "Consolas");
    g_b_bg = CreateSolidBrush(C_BG); g_b_panel = CreateSolidBrush(C_PANEL); g_b_edit = CreateSolidBrush(C_EDIT); g_b_log = CreateSolidBrush(C_LOG);
    memset(&wc, 0, sizeof wc); wc.lpfnWndProc = gui_proc; wc.hInstance = GetModuleHandleA(NULL);
    wc.hbrBackground = g_b_bg; wc.lpszClassName = "bpcoop_admin"; wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassA(&wc);
    sprintf(t, "Boiling Point co-op admin (%s)", *V.mode == 4 ? "guest" : "host");
    SetRect(&wr, 0, 0, 710, 712); AdjustWindowRect(&wr, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    g_gw = w = CreateWindowExA(0, "bpcoop_admin", t, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN,
                               40, 40, wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, wc.hInstance, NULL);
    /* players */
    gui_panel(X - 4, y0, W + 8, 178, A_PLAYERS, "PLAYERS");
    gui_ctl(w, "LISTBOX", "", WS_VSCROLL | LBS_NOTIFY | WS_TABSTOP, X + 6, y0 + 32, W - 12, 72, G_PL, A_PLAYERS);
    gui_label(w, "enemy toughness x", X + 6, y0 + 110, 104);
    gui_ctl(w, "EDIT", "1.5", ES_AUTOHSCROLL | WS_TABSTOP, X + 112, y0 + 111, 40, 22, G_TOUGH, A_PLAYERS);
    gui_ctl(w, "BUTTON", "Set", WS_TABSTOP, X + 158, y0 + 108, 60, 28, G_TOUGHB, A_PLAYERS);
    gui_ctl(w, "BUTTON", "Auto", WS_TABSTOP, X + 224, y0 + 108, 60, 28, G_TOUGHA, A_PLAYERS);
    gui_ctl(w, "BUTTON", "Refresh", WS_TABSTOP, X + 6, y0 + 142, 74, 28, G_PLREF, A_PLAYERS);
    gui_ctl(w, "BUTTON", "Go to", WS_TABSTOP, X + 86, y0 + 142, 74, 28, G_GOTO, A_PLAYERS);
    gui_ctl(w, "BUTTON", "Bring here", WS_TABSTOP, X + 166, y0 + 142, 80, 28, G_BRING, A_PLAYERS);
    gui_ctl(w, "BUTTON", "Bring all", WS_TABSTOP, X + 252, y0 + 142, 78, 28, G_BRINGALL, A_PLAYERS);
    /* teleport */
    y1 = y0 + 186;
    gui_panel(X - 4, y1, W + 8, 102, A_TELE, "POSITION / TELEPORT");
    gui_label(w, "X", X + 6, y1 + 32, 10); gui_ctl(w, "EDIT", "", ES_AUTOHSCROLL | WS_TABSTOP, X + 18, y1 + 33, 62, 22, G_X, A_TELE);
    gui_label(w, "Y", X + 86, y1 + 32, 10); gui_ctl(w, "EDIT", "", ES_AUTOHSCROLL | WS_TABSTOP, X + 98, y1 + 33, 62, 22, G_Y, A_TELE);
    gui_label(w, "Z", X + 166, y1 + 32, 10); gui_ctl(w, "EDIT", "", ES_AUTOHSCROLL | WS_TABSTOP, X + 178, y1 + 33, 62, 22, G_Z, A_TELE);
    gui_ctl(w, "BUTTON", "Teleport", WS_TABSTOP, X + 248, y1 + 30, 82, 28, G_TP, A_TELE);
    gui_ctl(w, "BUTTON", "Where am I", WS_TABSTOP, X + 6, y1 + 66, 82, 28, G_POS, A_TELE);
    gui_ctl(w, "BUTTON", "Mark", WS_TABSTOP, X + 94, y1 + 66, 58, 28, G_MARK, A_TELE);
    gui_ctl(w, "BUTTON", "Go to mark", WS_TABSTOP, X + 158, y1 + 66, 86, 28, G_BACK, A_TELE);
    gui_ctl(w, "BUTTON", "Unstuck", WS_TABSTOP, X + 250, y1 + 66, 80, 28, G_UP, A_TELE);
    gui_ctl(w, "BUTTON", "WORLD MAP", WS_TABSTOP, X + 168, y1 + 4, 162, 24, G_MAP, A_CHAR);
    /* character / world */
    y2 = y1 + 110;
    gui_panel(X - 4, y2, W + 8, 168, A_CHAR, "CHARACTER / WORLD");
    gui_label(w, "$", X + 6, y2 + 33, 10); gui_ctl(w, "EDIT", "1000", ES_AUTOHSCROLL | WS_TABSTOP, X + 18, y2 + 34, 74, 22, G_MONEY, A_CHAR);
    gui_ctl(w, "BUTTON", "Add money", WS_TABSTOP, X + 98, y2 + 31, 86, 28, G_MONEYB, A_CHAR);
    gui_ctl(w, "EDIT", "1", ES_AUTOHSCROLL | WS_TABSTOP, X + 198, y2 + 34, 34, 22, G_HOURS, A_CHAR);
    gui_ctl(w, "BUTTON", "+ hours", WS_TABSTOP, X + 238, y2 + 31, 92, 28, G_TIMEB, A_CHAR);
    gui_label(w, "faction", X + 6, y2 + 65, 44); gui_ctl(w, "EDIT", "", ES_AUTOHSCROLL | WS_TABSTOP, X + 52, y2 + 66, 32, 22, G_SIDE, A_CHAR);
    gui_label(w, "rank", X + 90, y2 + 65, 28); gui_ctl(w, "EDIT", "", ES_AUTOHSCROLL | WS_TABSTOP, X + 120, y2 + 66, 46, 22, G_RVAL, A_CHAR);
    gui_ctl(w, "BUTTON", "Set rank", WS_TABSTOP, X + 172, y2 + 63, 74, 28, G_RSET, A_CHAR);
    gui_ctl(w, "BUTTON", "Show ranks", WS_TABSTOP, X + 252, y2 + 63, 78, 28, G_RANKB, A_CHAR);
    gui_label(w, "skill 0-13", X + 6, y2 + 97, 58); gui_ctl(w, "EDIT", "", ES_AUTOHSCROLL | WS_TABSTOP, X + 66, y2 + 98, 32, 22, G_EXPI, A_CHAR);
    gui_label(w, "value", X + 104, y2 + 97, 32); gui_ctl(w, "EDIT", "", ES_AUTOHSCROLL | WS_TABSTOP, X + 138, y2 + 98, 46, 22, G_EXPV, A_CHAR);
    gui_ctl(w, "BUTTON", "Set skill", WS_TABSTOP, X + 190, y2 + 95, 74, 28, G_EXPB, A_CHAR);
    gui_ctl(w, "BUTTON", "Quests to log", WS_TABSTOP, X + 6, y2 + 130, 104, 28, G_QUESTS, A_CHAR);
    gui_ctl(w, "BUTTON", "Save profile", WS_TABSTOP, X + 116, y2 + 130, 104, 28, G_PSAVE, A_CHAR);
    gui_ctl(w, "BUTTON", "Load profile", WS_TABSTOP, X + 226, y2 + 130, 104, 28, G_PLOAD, A_CHAR);
    /* items */
    gui_panel(R - 4, y0, RW + 8, y2 + 168 - y0, A_ITEMS, "ITEMS & CARS");
    gui_ctl(w, "EDIT", "", ES_AUTOHSCROLL | WS_TABSTOP, R + 6, y0 + 35, 190, 22, G_FIND, A_ITEMS);
    gui_ctl(w, "BUTTON", "Find by name", WS_TABSTOP, R + 202, y0 + 32, 126, 28, G_FINDB, A_ITEMS);
    gui_ctl(w, "BUTTON", "Items the host has and I don't (guest)", WS_TABSTOP, R + 6, y0 + 66, 322, 28, G_HOSTB, A_ITEMS);
    gui_ctl(w, "LISTBOX", "", WS_VSCROLL | LBS_NOTIFY | WS_TABSTOP, R + 6, y0 + 102, 322, y2 - y0 - 46, G_IT, A_ITEMS);
    gui_ctl(w, "BUTTON", "All vehicles", WS_TABSTOP, R + 6, y2 + 61, 100, 28, G_CARS, A_TELE);
    gui_ctl(w, "BUTTON", "Spawn car here", WS_TABSTOP, R + 112, y2 + 61, 106, 28, G_BRINGCAR, A_TELE);
    gui_ctl(w, "BUTTON", "Borrow host car", WS_TABSTOP, R + 224, y2 + 61, 104, 28, G_BORROW, A_TELE);
    gui_ctl(w, "BUTTON", "Spawn list", WS_TABSTOP, R + 6, y2 + 95, 100, 28, G_SPAWNL, A_CMD);
    gui_ctl(w, "BUTTON", "Spawn here", WS_TABSTOP, R + 112, y2 + 95, 106, 28, G_SPAWN, A_CMD);
    gui_ctl(w, "BUTTON", "Return car", WS_TABSTOP, R + 224, y2 + 95, 104, 28, G_RETURN, A_TELE);
    gui_label(w, "count", R + 6, y2 + 131, 36); gui_ctl(w, "EDIT", "1", ES_AUTOHSCROLL | WS_TABSTOP, R + 44, y2 + 132, 46, 22, G_CNT, A_ITEMS);
    gui_ctl(w, "BUTTON", "Give me the selected item", WS_TABSTOP, R + 98, y2 + 129, 230, 28, G_GIVE, A_ITEMS);
    /* command + output */
    y3 = y2 + 176;
    gui_panel(X - 4, y3, 702 - X + 4 - 4, 712 - y3 - 8, A_CMD, "CONSOLE");
    gui_ctl(w, "EDIT", "", ES_AUTOHSCROLL | WS_TABSTOP, X + 6, y3 + 35, 592, 22, G_CMD, A_CMD);
    gui_ctl(w, "BUTTON", "Run", WS_TABSTOP, X + 604, y3 + 32, 80, 28, G_CMDB, A_CMD);
    g_gout = gui_ctl(w, "EDIT", "", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, X + 6, y3 + 66, 678, 712 - y3 - 8 - 74, G_OUT, A_CMD);
    gui_line("Admin menu. The box above runs any console command (help, cmd TEXT, exec FILE...).");
    gui_line("Double-click a player to go to them, an item to get it.");
    ShowWindow(w, SW_SHOWNOACTIVATE);
    SetTimer(w, 1, 80, NULL);
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN && msg.hwnd == GetDlgItem(w, G_CMD)) { SendMessageA(w, WM_COMMAND, MAKEWPARAM(G_CMDB, BN_CLICKED), 0); continue; }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN && msg.hwnd == GetDlgItem(w, G_FIND)) { SendMessageA(w, WM_COMMAND, MAKEWPARAM(G_FINDB, BN_CLICKED), 0); continue; }
        if (IsDialogMessageA(w, &msg)) continue;
        TranslateMessage(&msg); DispatchMessageA(&msg);
    }
    return 0;
}

static void sync_send(int host, void *p, int len)
{
    int i; DWORD now = GetTickCount();
    if (g_sync == INVALID_SOCKET) return;
    if (!host) { sendto(g_sync, (char *)p, len, 0, (struct sockaddr *)&g_sync_host, sizeof g_sync_host); return; }
    for (i = 0; i < 8; i++)
        if (g_guest_seen[i] && now - g_guest_seen[i] < 15000)
            sendto(g_sync, (char *)p, len, 0, (struct sockaddr *)&g_guest_addr[i], sizeof g_guest_addr[i]);
}

static BYTE *local_player(void)
{
    int p = V.clfocus(10); BYTE *e;
    if (p <= 0 || p >= 4096) return NULL;
    e = (BYTE *)V.sv_ent[p]; if (!is_play(e)) e = (BYTE *)g_cl_ent[p];
    return is_play(e) ? e : NULL;
}

static void abs_pos(BYTE *e, float *o)
{
    o[0] = ((float *)(e + 0x20))[0] + (g_worigin ? g_worigin[0] : 0);
    o[1] = ((float *)(e + 0x20))[1] + (g_worigin ? g_worigin[1] : 0);
    o[2] = ((float *)(e + 0x20))[2] + (g_worigin ? g_worigin[2] : 0);
}

static void move_ent(BYTE *e, const float *d)
{
    BYTE *rb; int k;
    if (!e || IsBadWritePtr(e + 0x20, 12)) return;
    for (k = 0; k < 3; k++) ((float *)(e + 0x20))[k] += d[k];
    rb = *(BYTE **)(e + 0x928);
    if (rb && !IsBadWritePtr(rb + 0xFC, 0x34)) {
        for (k = 0; k < 3; k++) ((float *)(rb + 0xFC))[k] += d[k];
        memset(rb + 0x118, 0, 12);                         /* no momentum carried over */
        if (g_relink) __try { g_relink(rb, NULL); } __except (EXCEPTION_EXECUTE_HANDLER) { logf("move: relink of %p faulted", (void *)e); }
    }
}

static int g_tp_quiet;
static int local_teleport(const float *absp)
{
    int p = V.clfocus(10), f4 = V.clfocus(4); BYTE *sv, *cl, *e; float cur[3], d[3];
    if (p <= 0 || p >= 4096 || !(e = local_player())) { aprint("teleport: no local player"); return 0; }
    if (f4 != p) { aprint("teleport: leave the vehicle first (focus %d, player %d)", f4, p); return 0; }
    abs_pos(e, cur);
    d[0] = absp[0] - cur[0]; d[1] = absp[1] - cur[1]; d[2] = absp[2] - cur[2];
    sv = (BYTE *)V.sv_ent[p]; cl = (BYTE *)g_cl_ent[p];
    if (is_play(sv)) move_ent(sv, d);
    if (is_play(cl) && cl != sv) move_ent(cl, d);
    if (!g_tp_quiet) aprint("teleport: player %d moved %.0f %.0f %.0f -> %.0f %.0f %.0f", p, cur[0], cur[1], cur[2], absp[0], absp[1], absp[2]);
    return 1;
}

static void send_tp(int host, int pid, const float *absp)
{
    struct ext_tp t; t.h.magic = SYNC_MAGIC; t.h.kind = K_TP; t.h.seq = GetTickCount();
    t.pid = pid; memcpy(t.pos, absp, 12);
    sync_send(host, &t, sizeof t);
}

/* ---- guest character profile ---- */
static void profile_path(char *out)
{
    char *s; strcpy(out, g_ini); s = strrchr(out, '\\'); strcpy(s ? s + 1 : out, "coop_profile.ini");
}

/* 0.15.6: a guest save also writes the character into the save slot's own file (Save\saveNN.bin): Xenus's
 * Load Game first checks that this file exists (LoadGame -> gfOpen) and silently did nothing before. Loading
 * such a slot joins the host (Load Game = New Game on the guest) and restores the character from that slot. */
static char g_guest_slot[MAX_PATH];
static void game_path(const char *rel, char *out)
{
    char *s; if (strchr(rel, ':') || (rel[0] == 0x5C && rel[1] == 0x5C)) { strcpy(out, rel); return; }
    strcpy(out, g_ini); s = strrchr(out, 0x5C); strcpy(s ? s + 1 : out, rel);
}
static void profile_save_to(const char *path, const char *why);
static void car_profile_save(const char *path); static void car_profile_load(const char *path);
static void profile_save(const char *why)
{
    char path[MAX_PATH]; profile_path(path); profile_save_to(path, why);
}
static void profile_save_to(const char *path_in, const char *why)
{
    char path[MAX_PATH], k[32], v[64], items[4096]; BYTE *e = local_player(); int p = V.clfocus(10), i, n = 0;
    if (!e) { aprint("profile: no local player, not saved"); return; }
    strcpy(path, path_in);
    sprintf(v, "%d", *(int *)(e + 0x1014C)); WritePrivateProfileStringA("profile", "money", v, path);
    for (i = 0; i < 14; i++) {
        sprintf(k, "exp%d", i); sprintf(v, "%.3f", ((float *)(e + 0x1A208))[i]);
        WritePrivateProfileStringA("profile", k, v, path);
    }
    items[0] = 0;
    if (g_invitem)
        for (i = 1; i < 0x190 && strlen(items) < sizeof items - 32; i++) {
            short sid = 0, cnt = 0; g_invitem((short)p, (short)i, &sid, &cnt);
            if (sid > 0 && cnt > 0) { sprintf(v, "%s%d:%d", n ? "," : "", sid, cnt); strcat(items, v); n++; }
        }
    if (n == 0) { char old[16]; if (GetPrivateProfileStringA("profile", "items", "", old, sizeof old, path)) { logf("profile: inventory reads empty (%s) - kept the saved items", why); goto skip_items; } }
    WritePrivateProfileStringA("profile", "items", items, path);
skip_items:
    car_profile_save(path);
    aprint("profile: saved (%s): money %d, %d inventory entries -> %s", why, *(int *)(e + 0x1014C), n, path);
}

static void profile_load(void)
{
    char path[MAX_PATH], k[32], v[64], items[4096], *t; BYTE *e = local_player(); int p = V.clfocus(10), i, added = 0;
    if (!e) { aprint("profile: no local player"); return; }
    profile_path(path);
    if (g_guest_slot_pending[0] && !g_guest_slot[0]) game_path(g_guest_slot_pending, g_guest_slot);
    if (g_guest_slot[0] && GetPrivateProfileStringA("profile", "money", "", v, sizeof v, g_guest_slot)) {
        strcpy(path, g_guest_slot); aprint("profile: restoring the character saved in %s", path);
    }
    if (GetPrivateProfileStringA("profile", "money", "", v, sizeof v, path) == 0) { aprint("profile: none saved yet (%s)", path); return; }
    *(int *)(e + 0x1014C) = atoi(v);
    for (i = 0; i < 14; i++) {
        sprintf(k, "exp%d", i);
        if (GetPrivateProfileStringA("profile", k, "", v, sizeof v, path)) ((float *)(e + 0x1A208))[i] = (float)atof(v);
    }
    GetPrivateProfileStringA("profile", "items", "", items, sizeof items, path);
    if (g_invadd && g_invitem) {   /* 0.16.21: totals per item kind, add what is missing, remove extra */
        static int want[0x2000], have[0x2000]; int removed = 0;
        memset(want, 0, sizeof want); memset(have, 0, sizeof have);
        for (t = strtok(items, ","); t; t = strtok(NULL, ",")) {
            int sid = atoi(t), cnt = strchr(t, ':') ? atoi(strchr(t, ':') + 1) : 0;
            if (sid > 0 && sid < 0x2000 && cnt > 0) want[sid] += cnt;
        }
        for (i = 1; i < 0x190; i++) { short sid = 0, cnt = 0; g_invitem((short)p, (short)i, &sid, &cnt); if (sid > 0 && sid < 0x2000 && cnt > 0) have[sid] += cnt; }
        for (i = 1; i < 0x2000; i++) {
            if (want[i] > have[i]) { g_invadd((short)p, (short)i, (unsigned short)(want[i] - have[i]), 0); added++; }
            else if (want[i] < have[i] && g_invrem) { g_invrem((short)p, (short)i, (unsigned short)(have[i] - want[i]), 0); removed++; }
        }
        logf("profile: inventory made equal to the save: %d kinds added, %d kinds reduced", added, removed);
    }
    aprint("profile: loaded: money %d, experience restored, %d item kinds topped up", *(int *)(e + 0x1014C), added);
    if (*V.mode == 4) car_profile_load(path);
}

/* ---- save hook (vital lsmSaveFile) ---- */
static int __cdecl my_lsmsave(char *name)
{
    static short hid[128]; static void *hsv[128], *hcl[128]; int n = 0, p, i, r, mode = *V.mode;
    if (mode == 4) {
        if (g_prof_on) {
            char slot[MAX_PATH];
            profile_save("guest pressed save");
            if (name && *name) {
                /* 0.15.7: create the file through vital (gfCreate) so the game's own file index knows it:
                 * Load / Delete open it with gfOpen, which only finds indexed files (gfFetch). */
                HMODULE vd = GetModuleHandleA("vital.dll");
                void *(__cdecl *gfc)(char *) = (void *(__cdecl *)(char *))GetProcAddress(vd, "gfCreate");
                void (__cdecl *gfx)(void *) = (void (__cdecl *)(void *))GetProcAddress(vd, "gfClose");
                void *fh;
                if (!gfc) gfc = (void *(__cdecl *)(char *))GetProcAddress(vd, "?gfCreate@@YAPAUGFILE@@PAD@Z");
                if (!gfx) gfx = (void (__cdecl *)(void *))GetProcAddress(vd, "?gfClose@@YAXPAUGFILE@@@Z");
                game_path(name, slot);
                fh = gfc ? gfc(name) : NULL;
                if (fh && gfx) gfx(fh); else DeleteFileA(slot);
                profile_save_to(slot, fh ? "save slot (indexed)" : "save slot (NOT indexed)");
            }
        }
        logf("save: guest save '%s' -> character profile only (the world belongs to the host)", name ? name : "?");
        return 0;
    }
    if (mode != 3 || !g_save_on) return mode == 1 ? g_lsm_body(name) : 0;
    for (p = 1; p < 4096 && n < 60; p++) {
        BYTE *e = (BYTE *)V.sv_ent[p]; int w;
        if (!is_play(e) || *(int *)(e + 0x1a4) == 0) continue;
        hid[n] = (short)p; n++;
        w = *(short *)(e + 0x1A1D6);
        if (w > 0 && w < 4096 && n < 60) { hid[n] = (short)w; n++; }
    }
    {   int nt = traffic_pids(hid + n, 120 - n), k, nc = nt;
        for (k = 0; k < nc; k++) if (V.sv_ent[hid[n + k]] && *(DWORD *)((BYTE *)V.sv_ent[hid[n + k]] + 8) == 'ecar') { BYTE *c = (BYTE *)V.sv_ent[hid[n + k]]; short drv = *(short *)(c + 0xC60);
            if (drv > 0 && drv <= 0xC00 && n + nt + 1 < 128 && V.sv_ent[drv] && !is_play((BYTE *)V.sv_ent[drv])) hid[n + nt++] = drv; }   /* its driver too */
        n += nt;
    }
    for (i = 0; i < n; i++) { hsv[i] = V.sv_ent[hid[i]]; hcl[i] = g_cl_ent[hid[i]]; V.sv_ent[hid[i]] = NULL; g_cl_ent[hid[i]] = NULL; }
    *V.mode = 1;
    r = g_lsm_body(name);
    *V.mode = mode;
    for (i = 0; i < n; i++) { V.sv_ent[hid[i]] = hsv[i]; g_cl_ent[hid[i]] = hcl[i]; }
    logf("save: host saved '%s' in co-op (result %d), %d guest/traffic entities left out", name ? name : "?", r, n);
    if (g_prof_on) { struct ext_cmd c; memset(&c, 0, sizeof c); c.h.magic = SYNC_MAGIC; c.h.kind = K_CMD; strcpy(c.text, "profile save"); sync_send(1, &c, sizeof c); }
    return r;
}

/* ---- missions ---- */
static DWORD ms_serialize(void)
{
    BYTE *f = g_ms_save, *buf = g_msbuf, *end = NULL;
    __asm { mov ecx, buf
            call f
            mov end, eax }
    return end > buf && end < buf + MS_MAX ? (DWORD)(end - buf) : 0;
}

static void ms_host_tick(void)
{
    static DWORD last, lastfull, hash, sent_logs; DWORD now = GetTickCount(), h = 2166136261u, i;
    if (now - last >= 10000) {   /* the blob has timers in it, so it differs every time: check every 10 s */
        DWORD len; last = now;
        len = ms_serialize();
        for (i = 0; i < len; i++) h = (h ^ g_msbuf[i]) * 16777619u;
        if (len && (h != hash || now - lastfull > 20000)) {
            if (h != hash && sent_logs++ < 30) logf("quests: host mission state changed (%lu bytes), sending to guests", len);
            hash = h; lastfull = now; g_ms_len = len; g_ms_ver++; g_ms_sendoff = 0;
        }
    }
    for (i = 0; i < 24 && g_ms_len && g_ms_sendoff < g_ms_len; i++) {
        static struct ext_ms m; DWORD n = g_ms_len - g_ms_sendoff; if (n > MS_CHUNK) n = MS_CHUNK;
        m.h.magic = SYNC_MAGIC; m.h.kind = K_MISSION; m.h.seq = now;
        m.ver = g_ms_ver; m.total = g_ms_len; m.off = g_ms_sendoff; m.len = (WORD)n;
        memcpy(m.d, g_msbuf + g_ms_sendoff, n);
        sync_send(1, &m, (int)(sizeof m - MS_CHUNK + n));
        g_ms_sendoff += n;
    }
}

static void ms_guest_rx(struct ext_ms *m, int n)
{
    DWORD i, chunks; BYTE *f = g_ms_load, *buf = g_msrx;
    if (n < (int)(sizeof *m - MS_CHUNK) || m->total > MS_MAX || m->off + m->len > m->total || m->off % MS_CHUNK) return;
    if (m->ver != g_ms_rxver || m->total != g_ms_rxlen) { g_ms_rxver = m->ver; g_ms_rxlen = m->total; memset(g_msgot, 0, sizeof g_msgot); }
    memcpy(g_msrx + m->off, m->d, m->len); g_msgot[m->off / MS_CHUNK] = 1;
    chunks = (g_ms_rxlen + MS_CHUNK - 1) / MS_CHUNK;
    for (i = 0; i < chunks; i++) if (!g_msgot[i]) return;
    if (g_ms_applied == g_ms_rxver) return;
    {   static DWORD lasthash; DWORD h = 2166136261u;
        for (i = 0; i < g_ms_rxlen; i++) h = (h ^ g_msrx[i]) * 16777619u;
        g_ms_applied = g_ms_rxver;
        if (h == lasthash) return;           /* periodic resend, nothing new */
        lasthash = h; }
    __asm { mov eax, buf
            call f }
    if (g_ms_target) g_ms_target();
    logf("quests: loaded the host's mission state (%lu bytes, version %lu)", g_ms_rxlen, g_ms_rxver);
}

/* ---- reputation ---- */
static void rank_host_tick(BYTE *g)
{
    static DWORD last; struct ext_ranks r; int s; DWORD now = GetTickCount();
    if (now - last < 2000) return;
    last = now;
    r.h.magic = SYNC_MAGIC; r.h.kind = K_RANKS; r.h.seq = now;
    for (s = 0; s < 16; s++) r.r[s] = *(float *)(g + 0x4C851C + s * 0x290);
    sync_send(1, &r, sizeof r);
}

/* sideAddRank also lights the relation arrow on the left of the HUD: table game +0x7F4BAC + side*0x30
 * (+0 until = DrawFrameTime + 3, +0xC start time, +0x10 direction +1/-1) and msgSendOutside(3, 0x8080,
 * side, dir) to Xenus. sideSetRank does not, so the guest saw no arrow; do the same here. */
static void rank_guest_rx(BYTE *g, struct ext_ranks *r)
{
    int s; static int logs, first = 1;
    for (s = 0; s < 16; s++) {
        float cur = *(float *)(g + 0x4C851C + s * 0x290);
        if (r->r[s] != r->r[s] || cur == r->r[s]) continue;
        if (logs++ < 40) logf("reputation: side %d %.2f -> %.2f (from host)", s, cur, r->r[s]);
        if (g_setrank) g_setrank(s, r->r[s]); else *(float *)(g + 0x4C851C + s * 0x290) = r->r[s];
        if (!first && g_frametime && (r->r[s] - cur > 0.001f || cur - r->r[s] > 0.001f)) {
            BYTE *hud = g + 0x7F4BAC + s * 0x30; int dir = r->r[s] > cur ? 1 : -1;
            *(float *)hud = *g_frametime + 3.0f; *(float *)(hud + 0xC) = *g_frametime; hud[0x10] = (BYTE)(char)dir;
            if (g_msgout) g_msgout(3, 0x8080, (void *)(INT_PTR)s, (void *)(INT_PTR)dir);
        }
    }
    first = 0;   /* no arrows for the values copied right after joining */
}

/* called from both side-channel receive loops for kinds >= 4 */
static void inv_host_rx(BYTE *b, int n);
static void inv_guest_rx(BYTE *b, int n);
static void host_have_rx(BYTE *b, int n);
static void ext_recv(int host, BYTE *b, int n)
{
    struct ext_hdr *h = (struct ext_hdr *)b; BYTE *g = (BYTE *)GetModuleHandleA("game.dll");
    if (n < (int)sizeof *h || h->magic != SYNC_MAGIC || !g) return;
    if (h->kind == K_RANKS && !host && g_rank_on && n >= (int)sizeof(struct ext_ranks)) rank_guest_rx(g, (struct ext_ranks *)b);
    else if (h->kind == K_MISSION && !host && g_ms_on && g_ms_load) ms_guest_rx((struct ext_ms *)b, n);
    else if (h->kind == K_TP && n >= (int)sizeof(struct ext_tp)) {
        struct ext_tp *t = (struct ext_tp *)b;
        if (t->pid == -1 || t->pid == V.clfocus(10)) { aprint("teleport requested by the other machine"); local_teleport(t->pos); }
    } else if (h->kind == 8 || h->kind == 13) { if (host) inv_host_rx(b, n);
    } else if (h->kind == 9 || h->kind == 14) { if (!host) inv_guest_rx(b, n);
    } else if (h->kind == 11) { if (host) host_have_rx(b, n);
    } else if (h->kind == 12) { if (!host) dead_guest_rx(b, n);
    } else if (h->kind == 15) { if (host) host_hold_rx(b, n);
    } else if (h->kind == 16) { if (!host) guest_apos_rx(b, n);
    } else if (h->kind == 18) { if (!host) guest_vpos_rx(b, n);
    } else if (h->kind == 19) { tmoney_rx(host, b, n);
    } else if (h->kind == 20) { pinv_rx(host, b, n);
    } else if (h->kind == 21) { reward_rx(host, b, n);
    } else if (h->kind == 22) { carx_rx(host, b, n);
    } else if (h->kind == 23) { if (host) spawn_rx(b, n);
    } else if (h->kind == 24) { if (host) host_ncar_rx(b, n); else guest_ncar_rx(b, n);
    } else if (h->kind == 25) { if (host) host_carin_rx(b, n);
    } else if (h->kind == 17) { if (host) host_sleep_rx(b, n);
    } else if (h->kind == K_CMD && n >= (int)sizeof(struct ext_cmd)) {
        struct ext_cmd *c = (struct ext_cmd *)b; c->text[sizeof c->text - 1] = 0;
        if (!strcmp(c->text, "profile save") && g_prof_on) profile_save("host saved the game");
    }
}

/* ---- admin commands ---- */
static int find_other_player(int skip_local, BYTE **out)
{
    int me = V.clfocus(10), p;
    for (p = 1; p < 4096; p++) {
        BYTE *e = (BYTE *)g_cl_ent[p]; if (!is_play(e)) e = (BYTE *)V.sv_ent[p];
        if (!is_play(e) || (skip_local && p == me)) continue;
        if (IsBadReadPtr(e, 0x30)) continue;
        if (out) *out = e;
        return p;
    }
    return 0;
}

static void admin_exec(char *line, int depth)
{
    char cmd[64] = "", a1[128] = "", a2[64] = "", a3[64] = ""; int host = *V.mode == 3, me = V.clfocus(10);
    BYTE *g = (BYTE *)GetModuleHandleA("game.dll"), *e = local_player(); static float mark[3]; static int marked;
    while (*line == ' ' || *line == '\t') line++;
    if (!*line || *line == '#' || (line[0] == '/' && line[1] == '/')) return;
    sscanf(line, "%63s %127s %63s %63s", cmd, a1, a2, a3); _strlwr(cmd);
    if (!strcmp(cmd, "help")) {
        aprint("players | pos | tp X Y Z | goto PID | bring PID|all | mark | back | up [units]");
        aprint("rank | rank SIDE VALUE (host) | money AMOUNT | exp INDEX VALUE | time +HOURS (host)");
        aprint("quests (print active missions to the log) | cmd TEXT (game console command, e.g. cmd GET TIME)");
        aprint("profile save | profile load (guest character) | exec FILE (one command per line, 'wait MS')");
        aprint("give SID [COUNT] | finditem TEXT (item SIDs by name) | hostitems (guest: items the host has and you lack)");
        aprint("toughness [X|auto] (host: enemies take 1/X damage; auto = 1 + 0.5 per extra player)");
        aprint("cars [TEXT] (cars you can bring) | bringcar PID|TEXT (move that car next to you)");
        aprint("drive [TEXT|PID] (guest: get in the nearest host car) | getout");
        aprint("newcars [TEXT] (every vehicle in the game) | newcar SID|NAME (a new, unlocked one next to you)");
        aprint("spawnlist [TEXT] | spawn NUMBER (make it next to you) | borrow [PID] (guest: take a host car) | returncar");
    } else if (!strcmp(cmd, "players")) {
        int p; for (p = 1; p < 4096; p++) {
            BYTE *x = (BYTE *)V.sv_ent[p], *c = (BYTE *)g_cl_ent[p]; float q[3];
            if (!is_play(x)) x = c; if (!is_play(x) || IsBadReadPtr(x, 0x1A240)) continue;
            abs_pos(x, q);
            aprint("pid %d%s owner %d at %.0f %.0f %.0f money %d side %d%s", p, p == me ? " (me)" : "", *(int *)(x + 0x1a4),
                   q[0], q[1], q[2], *(int *)(x + 0x1014C), side_of(g, p), V.sv_ent[p] ? "" : " (remote copy)");
        }
    } else if (!strcmp(cmd, "pos")) {
        float q[3]; if (!e) { aprint("no local player"); return; }
        abs_pos(e, q); aprint("me (pid %d) at %.1f %.1f %.1f", me, q[0], q[1], q[2]);
    } else if (!strcmp(cmd, "maptp")) {
        float q[3]; if (sscanf(line, "%*s %f %f", &q[0], &q[2]) != 2) { aprint("maptp X Z (teleport with a safe landing; the map window uses it)"); return; }
        map_tp_start(q[0], q[2]);
    } else if (!strcmp(cmd, "map")) {
        aprint("map: press WORLD MAP in the admin menu");
    } else if (!strcmp(cmd, "tp")) {
        float q[3]; if (sscanf(line, "%*s %f %f %f", &q[0], &q[1], &q[2]) != 3) { aprint("tp X Y Z"); return; }
        local_teleport(q);
    } else if (!strcmp(cmd, "up")) {
        float q[3]; if (!e) return; abs_pos(e, q); q[1] += a1[0] ? (float)atof(a1) : 300.0f; local_teleport(q);
    } else if (!strcmp(cmd, "mark")) {
        if (!e) return; abs_pos(e, mark); marked = 1; aprint("marked %.0f %.0f %.0f", mark[0], mark[1], mark[2]);
    } else if (!strcmp(cmd, "back")) {
        if (!marked) aprint("no mark yet"); else local_teleport(mark);
    } else if (!strcmp(cmd, "goto")) {
        int p = a1[0] ? atoi(a1) : find_other_player(1, NULL); BYTE *x; float q[3];
        x = (p > 0 && p < 4096) ? (BYTE *)g_cl_ent[p] : NULL; if (!is_play(x)) x = (p > 0 && p < 4096) ? (BYTE *)V.sv_ent[p] : NULL;
        if (!is_play(x) || p == me) { aprint("goto: no other player %d", p); return; }
        abs_pos(x, q); q[0] += 120.0f; local_teleport(q);
    } else if (!strcmp(cmd, "bring")) {
        float q[3]; int p = !_stricmp(a1, "all") || !a1[0] ? -1 : atoi(a1);
        if (!e) { aprint("no local player"); return; }
        abs_pos(e, q); q[0] += 120.0f;
        send_tp(host, p, q);
        aprint("bring: asked %s to move next to me", p == -1 ? "every other player" : "that player");
    } else if (!strcmp(cmd, "rank")) {
        int s;
        if (a1[0] && a2[0]) {
            s = atoi(a1); if (s < 0 || s > 15) return;
            if (g_setrank) g_setrank(s, (float)atof(a2));
            aprint("side %d rank set to %.2f%s", s, (float)atof(a2), host ? "" : " (the host will overwrite it)");
        } else for (s = 0; s < 16; s++) {
            int *list = (int *)(g + 0x4C8290 + s * 0x290), cnt = list[0x80];
            if (cnt) aprint("side %d: rank %.2f, %d units, enemies listed %d", s, *(float *)(g + 0x4C851C + s * 0x290), cnt, *(int *)(g + 0x4C8290 + s * 0x290 + 0x288));
        }
    } else if (!strcmp(cmd, "money")) {
        if (!e) return; *(int *)(e + 0x1014C) += atoi(a1); aprint("money now %d", *(int *)(e + 0x1014C));
    } else if (!strcmp(cmd, "exp")) {
        int i = atoi(a1); if (!e || i < 0 || i > 13) { aprint("exp INDEX(0-13) VALUE"); return; }
        ((float *)(e + 0x1A208))[i] = (float)atof(a2); aprint("experience %d = %.2f", i, ((float *)(e + 0x1A208))[i]);
    } else if (!strcmp(cmd, "time")) {
        float h = (float)atof(a1);
        if (!host) { aprint("time: host only (the guest's clock follows the host)"); return; }
        *(float *)(g + GT_START) += h * 3600.0f; aprint("time moved by %.1f hours", h);
    } else if (!strcmp(cmd, "quests")) {
        fn_v15 pr = (fn_v15)GetProcAddress((HMODULE)g, "?missionPrintActive@@YAXXZ");
        if (pr) pr(); aprint("active missions printed to the log (lines 'con:')");
    } else if (!strcmp(cmd, "cmd")) {
        char *t = line + 3; int r = 0; while (*t == ' ') t++;
        if (g_gamecon) r = g_gamecon(t);
        if (!r && g_vitalcon) g_vitalcon(t);
        aprint("cmd '%s' sent (game parser %s)", t, r ? "handled it" : "did not, passed to the engine");
    } else if (!strcmp(cmd, "toughness")) {
        if (!host) { aprint("toughness: host only (the host's world decides how much enemies take)"); return; }
        if (!_stricmp(a1, "auto")) g_tough_set = 0.0f; else if (a1[0]) g_tough_set = (float)atof(a1);
        aprint("enemy toughness now x%.2f (%s, %.0f player(s)) - enemies take 1/%.2f of the damage, head shots still kill",
               tough_mult(), (g_tough_set >= 0 ? g_tough_set : g_tough_ini) > 0 ? "fixed" : "auto", coop_players(), tough_mult());
    } else if (!strcmp(cmd, "spawnlist")) {
        char *t = line + 9; while (*t == ' ') t++; spawn_list(t);
    } else if (!strcmp(cmd, "spawn")) {
        char *t = line + 5; while (*t == ' ') t++; spawn_cmd(t);
    } else if (!strcmp(cmd, "borrow")) {
        car_borrow(atoi(a1));
    } else if (!strcmp(cmd, "returncar")) {
        car_return();
    } else if (!strcmp(cmd, "newcars")) {
        char *t = line + 7; while (*t == ' ') t++; newcar_list(t);
    } else if (!strcmp(cmd, "newcar")) {
        char *t = line + 6; while (*t == ' ') t++; newcar_cmd(t);
    } else if (!strcmp(cmd, "drive") || !strcmp(cmd, "getout") || !strcmp(cmd, "testkeys")) {
        char *t = line + strlen(cmd); while (*t == ' ') t++; ncar_cmd(cmd, t);
    } else if (!strcmp(cmd, "cars")) {
        char *t = line + 4; while (*t == ' ') t++; cars_list(t);
    } else if (!strcmp(cmd, "bringcar")) {
        char *t = line + 8; while (*t == ' ') t++; car_bring(t);
    } else if (!strcmp(cmd, "give")) {
        give_item(atoi(a1), a2[0] ? atoi(a2) : 1);
    } else if (!strcmp(cmd, "finditem")) {
        char *t = line + 8; while (*t == ' ') t++; find_item(t);
    } else if (!strcmp(cmd, "hostitems")) {
        if (host) aprint("hostitems: guest only"); else pinv_request();
    } else if (!strcmp(cmd, "profile")) {
        if (!_stricmp(a1, "save")) profile_save("admin command"); else if (!_stricmp(a1, "load")) profile_load(); else aprint("profile save|load");
    } else if (!strcmp(cmd, "exec")) {
        char path[MAX_PATH], l[256]; FILE *f;
        if (depth > 3) return;
        if (strchr(a1, ':')) strcpy(path, a1); else { char *s; strcpy(path, g_ini); s = strrchr(path, '\\'); strcpy(s ? s + 1 : path, a1); }
        if (!(f = fopen(path, "r"))) { aprint("exec: cannot open %s", path); return; }
        aprint("exec %s", path);
        while (fgets(l, sizeof l, f)) {
            size_t k = strlen(l); while (k && (l[k - 1] == '\n' || l[k - 1] == '\r')) l[--k] = 0;
            if (!_strnicmp(l, "wait ", 5)) { admin_push(l); continue; }   /* waits are queued in order */
            admin_push(l);
        }
        fclose(f);
    } else aprint("unknown command '%s' (help)", cmd);
}

typedef void (__cdecl *fn_smorig)(int smid, float *o);
typedef int (__cdecl *fn_wtrace)(float *a, float *dir, float len, void *tr, short *ign, int x1, int *x2, int x3, int flags);
static int g_tp_hold, g_tp_smid; static DWORD g_tp_t0, g_tp_loaded_t; static float g_tp_pos[3], g_tp_level;
static int local_teleport(const float *absp);
static int ground_at(float x, float z, float top, float *gy)
{
    static fn_wtrace tr; float a[3], dir[3] = { 0.0f, -1.0f, 0.0f }; BYTE buf[512]; int k, r = 0;
    if (!tr) tr = (fn_wtrace)GetProcAddress(GetModuleHandleA("vital.dll"), "?wldTraceSegment@@YAHQAM0MPAUt_trace@@PAFHPAHHH@Z");
    if (!tr) return 0;
    for (k = 0; k < 2 && !r; k++) {                     /* absolute coordinates first, then window ones */
        a[0] = x - (k && g_worigin ? g_worigin[0] : 0); a[1] = top - (k && g_worigin ? g_worigin[1] : 0); a[2] = z - (k && g_worigin ? g_worigin[2] : 0);
        memset(buf, 0, sizeof buf);
        __try { r = tr(a, dir, 60000.0f, buf, NULL, 0, NULL, 0, 0x204); } __except (EXCEPTION_EXECUTE_HANDLER) { r = 0; }
        if (r) { *gy = top - *(float *)(buf + 0x10); if (!(*gy > top - 60001.0f && *gy < top)) r = 0; }
    }
    return r;
}
static void map_tp_start(float x, float z)
{
    static fn_smorig so; float o[3]; int col, row;
    if (!g_map_cal || g_map_S <= 0) { aprint("map: the world is not calibrated yet - open the map once the game is loaded"); return; }
    if (!so) so = (fn_smorig)GetProcAddress(GetModuleHandleA("vital.dll"), "?wldGetSmOrigin@@YAXHQAM@Z");
    col = (int)floor((x - g_map_offx) / g_map_S + 0.5f); row = (int)floor((z - g_map_offz) / g_map_S + 0.5f);
    if (col < 0 || row < 0 || col > 127 || row > 127 || !so) { aprint("map: that point is outside the world"); return; }
    g_tp_smid = row * 128 + col + 1;
    __try { so(g_tp_smid, o); } __except (EXCEPTION_EXECUTE_HANDLER) { o[1] = 0; }
    g_tp_level = o[1];
    g_tp_pos[0] = x; g_tp_pos[1] = o[1] + 2500.0f; g_tp_pos[2] = z;
    g_tp_hold = 1; g_tp_t0 = GetTickCount(); g_tp_loaded_t = 0;
    if (!local_teleport(g_tp_pos)) { g_tp_hold = 0; return; }
    aprint("map: teleporting to %.0f %.0f (map part %d) - holding you in the air until it has loaded...", x, z, g_tp_smid);
}
static void map_tp_tick(void)
{
    static BYTE ***smp; DWORD now = GetTickCount(); int loaded;
    if (!g_tp_hold) return;
    if (!smp) smp = (BYTE ***)GetProcAddress(GetModuleHandleA("vital.dll"), "?SmPtr@@3PAPAVt_staticmesh@@A");
    loaded = smp && g_tp_smid > 0 && g_tp_smid < 0x4000 && ((BYTE **)smp)[g_tp_smid] != NULL;
    if (loaded && !g_tp_loaded_t) g_tp_loaded_t = now;
    if ((g_tp_loaded_t && now - g_tp_loaded_t > 1500) || now - g_tp_t0 > 15000) {
        float gy, q[3]; int ok = ground_at(g_tp_pos[0], g_tp_pos[2], g_tp_level + 30000.0f, &gy);
        q[0] = g_tp_pos[0]; q[2] = g_tp_pos[2]; q[1] = ok ? gy + 90.0f : g_tp_level + 300.0f;
        g_tp_hold = 0; g_tp_quiet = 1; local_teleport(q); g_tp_quiet = 0;
        aprint("map: arrived at %.0f %.0f %.0f (%s)", q[0], q[1], q[2], ok ? "on the ground" : loaded ? "ground not found - use Unstuck if stuck" : "the map part did not load in 15 s");
        return;
    }
    g_tp_quiet = 1; local_teleport(g_tp_pos); g_tp_quiet = 0;    /* stay up there, no falling */
}
static void map_game_tick(void)
{
    static DWORD t; static int cal_logged; DWORD now = GetTickCount(); int p, n = 0, me = V.clfocus(10);
    if (!g_mapw || now - t < 400) return;
    t = now;
    if (!g_map_cal) {
        HMODULE v = GetModuleHandleA("vital.dll"); float *cs = (float *)GetProcAddress(v, "?WldCellSize@@3MA");
        fn_smorig so = (fn_smorig)GetProcAddress(v, "?wldGetSmOrigin@@YAXHQAM@Z"); float o[3], o1[3]; int ref = 30 * 128 + 10;
        if (!cs || !so || !(*cs > 100.0f)) { if (!cal_logged++) logf("map: cell size not found (%p %p)", (void *)cs, (void *)so); return; }
        __try { so(ref, o); so(1, o1); } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
        g_map_S = *cs; g_map_offx = o[0] - ((ref - 1) & 127) * *cs; g_map_offz = o[2] - ((ref - 1) >> 7) * *cs; g_map_cal = 1;
        logf("map: cell size %.0f, offset %.0f %.0f (cell 1 centre %.0f %.0f %.0f)", g_map_S, g_map_offx, g_map_offz, o1[0], o1[1], o1[2]);
        {   BYTE *e = local_player(); if (e) { float a[3]; abs_pos(e, a);
            logf("map: me at %.0f %.0f %.0f, my map part %d, the formula says %d", a[0], a[1], a[2], (int)*(short *)(e + 0x16),
                 (int)floor((a[2] - g_map_offz) / g_map_S + 0.5f) * 128 + (int)floor((a[0] - g_map_offx) / g_map_S + 0.5f) + 1); } }
    }
    for (p = 1; p < 4096 && n < 96; p++) {
        BYTE *x = (BYTE *)V.sv_ent[p]; DWORD ty; float a[3];
        if ((!x || IsBadReadPtr(x, 0x30)) && g_cl_ent) x = (BYTE *)g_cl_ent[p];
        if (!x || IsBadReadPtr(x, 0x30)) continue;
        ty = *(DWORD *)(x + 8);
        if (is_play(x)) { abs_pos(x, a); g_mdot[n].x = a[0]; g_mdot[n].z = a[2]; g_mdot[n].pid = p; g_mdot[n].kind = p == me ? 0 : 1; n++; }
        else if (is_vehicle_type(ty) && n < 80) { abs_pos(x, a); g_mdot[n].x = a[0]; g_mdot[n].z = a[2]; g_mdot[n].pid = p; g_mdot[n].kind = 2; n++; }
    }
    {   int i, j; for (i = 0; i < n; i++) for (j = i + 1; j < n; j++) if (g_mdot[j].kind > g_mdot[i].kind) { struct map_dot t2 = g_mdot[i]; g_mdot[i] = g_mdot[j]; g_mdot[j] = t2; } }
    g_nmdot = n;
}
static void admin_tick(int ready)
{
    static DWORD wait_until, st_t; static int autoexec_done;
    char line[256];
    if (ready) { map_game_tick(); map_tp_tick(); }
    if (g_gui_on && GetTickCount() - st_t > 500) {     /* 0.16.13: admin menu header */
        BYTE *e = ready ? local_player() : NULL; int p, n = 0; st_t = GetTickCount();
        if (e) {
            for (p = 1; p < 4096; p++) { BYTE *x = (BYTE *)V.sv_ent[p]; if (!is_play(x) && g_cl_ent) x = (BYTE *)g_cl_ent[p]; if (is_play(x)) n++; }
            g_st_pid = V.clfocus(10); g_st_money = *(int *)(e + 0x1014C); g_st_players = n;
            g_st_tough = *V.mode == 3 ? tough_mult() : 0.0f;
        }
        g_st_ready = e != NULL;
    }
    if (ready && !autoexec_done) {
        char path[MAX_PATH], *s; autoexec_done = 1;
        const char *role = *V.mode == 4 ? "coop_autoexec_guest.txt" : "coop_autoexec_host.txt";
        strcpy(path, g_ini); s = strrchr(path, '\\'); strcpy(s ? s + 1 : path, role);
        if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) { char c2[64]; sprintf(c2, "exec %s", role); admin_push(c2); }
        else {
            strcpy(path, g_ini); s = strrchr(path, '\\'); strcpy(s ? s + 1 : path, "coop_autoexec.txt");
            if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) admin_push("exec coop_autoexec.txt");
        }
    }
    while (GetTickCount() >= wait_until) {
        int got = 0;
        EnterCriticalSection(&g_aq_cs);
        if (g_aq_t != g_aq_h) { strcpy(line, g_aq[g_aq_t % 32]); g_aq_t++; got = 1; }
        LeaveCriticalSection(&g_aq_cs);
        if (!got) break;
        if (!_strnicmp(line, "wait ", 5)) { wait_until = GetTickCount() + (DWORD)atoi(line + 5); break; }
        aprint("> %s", line);
        admin_exec(line, 0);
    }
}

static void install_015(BYTE *g, int host)
{
    HMODULE v = GetModuleHandleA("vital.dll"); BYTE *ls;
    InitializeCriticalSection(&g_aq_cs); g_inited15 = 1;
    g_admin_on = GetPrivateProfileIntA("coop", "admin_console", 1, g_ini);
    g_ms_on = GetPrivateProfileIntA("coop", "sync_quests", 1, g_ini);
    g_rank_on = GetPrivateProfileIntA("coop", "sync_reputation", 1, g_ini);
    g_prof_on = GetPrivateProfileIntA("coop", "guest_profile", 1, g_ini);
    g_save_on = GetPrivateProfileIntA("coop", "host_coop_save", 1, g_ini);
    g_setrank = (fn_setrank)GetProcAddress((HMODULE)g, "?sideSetRank@@YAXHM@Z");
    g_ms_target = (fn_v15)GetProcAddress((HMODULE)g, "?missionUpdateTargetPointer@@YAXXZ");
    g_gamecon = (fn_gcon)GetProcAddress((HMODULE)g, "?gameConParseCmd@@YAHPAD@Z");
    /* vital exports some functions under their plain names only (0.15 looked for the decorated ones) */
    g_vitalcon = (fn_ccon)GetProcAddress(v, "conParseCmd");
    if (!g_vitalcon) g_vitalcon = (fn_ccon)GetProcAddress(v, "?conParseCmd@@YAXPAD@Z");
    g_invitem = (fn_invitem)GetProcAddress(v, "stInventoryGetItem");
    if (!g_invitem) g_invitem = (fn_invitem)GetProcAddress(v, "?stInventoryGetItem@@YAXFFPAF0@Z");
    g_invcount = (fn_invcount)GetProcAddress(v, "stInventoryItemCount");
    if (!g_invcount) g_invcount = (fn_invcount)GetProcAddress(v, "?stInventoryItemCount@@YAHFF@Z");
    g_invrem = (fn_invadd)GetProcAddress(v, "stInventoryRemove");
    if (!g_invrem) g_invrem = (fn_invadd)GetProcAddress(v, "?stInventoryRemove@@YAXFFGH@Z");
    g_invadd = (fn_invadd)GetProcAddress(v, "stInventoryAdd");
    if (!g_invadd) g_invadd = (fn_invadd)GetProcAddress(v, "?stInventoryAdd@@YAXFFGH@Z");
    g_msgout = (fn_msgout)GetProcAddress(v, "msgSendOutside");
    if (!g_msgout) g_msgout = (fn_msgout)GetProcAddress(v, "?msgSendOutside@@YAHHHPAX0@Z");
    g_frametime = (float *)GetProcAddress(v, "?DrawFrameTime@@3MA");
    if (!host) install_taxi(g);
    g_relink = (fn_relink)GetProcAddress(v, "?Relink@t_rigidbody@@QAEXXZ");
    if (!g_worigin) g_worigin = (float *)GetProcAddress(v, "?WindowOrigin@@3PAMA");
    /* missionSave: mov eax,[62292BE4] ; push ebx ; push ebp.  missionLoad: push ebx ; push ebp ; push esi ; mov esi,[get_i] */
    if (g[0xBA670] == 0xA1 && *(DWORD *)(g + 0xBA671) == (DWORD)(g + 0x292BE4) && g[0xBA675] == 0x53) g_ms_save = g + 0xBA670;
    if (g[0xBA7A0] == 0x53 && g[0xBA7A1] == 0x55 && g[0xBA7A2] == 0x56 && g[0xBA7A3] == 0x8B && g[0xBA7AA] == 0x68) g_ms_load = g + 0xBA7A0;
    if (!g_ms_save || !g_ms_load) { logf("0.15: missionSave/Load bytes differ (%p %p), quest sync off", (void *)g_ms_save, (void *)g_ms_load); g_ms_on = 0; }
    ls = (BYTE *)GetProcAddress(v, "?lsmSaveFile@@YAHPAD@Z");
    if (ls && ls[0] == 0x83 && ls[1] == 0x3D && ls[6] == 1 && ls[7] == 0x74 && ls[8] == 0x03 && ls[12] == 0x53) {
        g_lsm_body = (fn_lsmsave)(ls + 12);
        jmp_hook(ls, (void *)my_lsmsave);
    } else logf("0.15: lsmSaveFile bytes differ, co-op save not installed");
    logf("0.15: admin_console=%d sync_quests=%d sync_reputation=%d guest_profile=%d host_coop_save=%d | save hook %s, mission %p/%p, rank %p, inv %p/%p/%p",
         g_admin_on, g_ms_on, g_rank_on, g_prof_on, g_save_on, g_lsm_body ? "on" : "off", (void *)g_ms_save, (void *)g_ms_load,
         (void *)g_setrank, (void *)g_invitem, (void *)g_invcount, (void *)g_invadd);
    if (g_admin_on) CreateThread(NULL, 0, admin_console_thread, NULL, 0, NULL);
    g_gui_on = GetPrivateProfileIntA("coop", "admin_gui", 1, g_ini);
    if (g_gui_on) CreateThread(NULL, 0, admin_gui_thread, NULL, 0, NULL);
}

static void tick_015(BYTE *g, int host, int ready)
{
    static DWORD ready_at, last_prof; static int restored; DWORD now = GetTickCount();
    if (!g_inited15) return;
    if (ready && !ready_at) ready_at = now;
    if (host && ready && g_sync != INVALID_SOCKET) {
        if (g_rank_on) rank_host_tick(g);
        if (g_ms_on) ms_host_tick();
    }
    if (!host && ready && g_prof_on && local_player()) {
        if (!restored && now - ready_at > 8000) { restored = 1; profile_load(); last_prof = now; }
        if (restored && now - last_prof > 120000) { last_prof = now; profile_save("every 2 minutes"); }
    }
    admin_tick(ready);
}

/* ---- 0.15.1 guest: taxi and other "use" actions on host-run objects ----
 * t_player::StateManual (+0x73B30..) takes the pointed pid (+0x1A138), needs sv_ent[pid] (je +0x73B51 ->
 * +0x74075 when NULL), then switches on the object's vcall +0x7C (0..15; 15 = taxi stand ->
 * msgOpenMapTaxi +0xDEE0). On the guest, host-run objects are cl-only, so pressing use did nothing. The
 * NULL branch now goes through guest_use_nosv first: taxi -> open the taxi map here. Picking a destination
 * sends 0x808B to gameMsgHandler -> taxiMoveTo(smid) (+0xC87A0, call at +0x15334): it creates a taxi car,
 * charges money, loads the destination and moves the player. That is a single-player routine, so the
 * guest runs it with stMode 1 for the call (like guest-local vehicle use). */
static BYTE *g_sm_exit; static fn_v15 g_opentaxi; static BYTE *g_taxi_fn;

/* ==== 0.16 guest: talk, loot, pick up on the HOST's objects ===============================================
 * t_player::StateManual's action switch (vcall +0x7C of the object): 1/12 take (SidActionTake), 2 search a
 * body (qfmLock + msgShowInventory(7, pid)), 3 talk (dlgStart(sid, pid, 0)), 5/6/8 vehicle, 15 taxi.
 *  - TAKE: SidActionTake already speaks the engine's own multiplayer protocol: in stMode 4 it sends msg 0x78
 *    (player, object) to the host; the host's ParseReliable checks the object, removes it and answers 0x79
 *    (sid) to that machine, whose ParseReliable then runs DoInventoryAdd(sid) on its player.
 *  - TALK: dlgStart / dlgNewFrame / tradeStart only run in stMode 1 or 3 and dlgNewFrame sits in the campaign
 *    block the guest skips. The guest runs them with stMode 1 for the call; both null-check sv_ent[npc], so the
 *    host's NPC needs no sv entry. Dialog effects (quest flags, money, trade) happen on the guest only.
 *  - BODIES: an inventory lives on the machine that runs the object (vital stInventory*, keyed by pid). The
 *    guest asks the host for the body's items (side channel kind 8), the host answers with the list (9), the
 *    guest rebuilds that inventory locally and opens the normal search screen. Whatever the guest takes out
 *    (or puts in) goes back as the new list (10), and the host adds/removes the difference on its body.
 *  - VEHICLES of the host: NOT done. The host's msgVehicleUse (msg 0x99) needs sv_ent[player]; the guest's
 *    player is not a server entity on the host, and in that case it calls EN_RemoveFromScene on the VEHICLE. */
static int g_interact_on, g_trace_pid, g_pick_tried, g_nactfn;
static void pick_init(void);
static int has_action_fn(BYTE *e);
static void proxy_on(int pid);
static void __cdecl proxy_off(void);
static int patch_call_keep(BYTE *at, void *to, void **orig);
#define K_INVREQ  8
#define K_INVDATA 9
#define K_INVSET  10
#define INV_MAX   200
#pragma pack(push, 1)
struct ext_inv { struct ext_hdr h; int pid; float maxw; int n; short it[INV_MAX][2]; };
#pragma pack(pop)
typedef void (__fastcall *fn_take)(void *self, void *edx, int pid, int sid);
typedef int (__cdecl *fn_dlgstart)(int sid, int pid, int z);
typedef void (__cdecl *fn_showinv)(int kind, int pid);
typedef void (__cdecl *fn_invdel)(short pid);
typedef void (__cdecl *fn_invcreate)(short pid, float maxw);
typedef float (__cdecl *fn_invmaxw)(short pid);
typedef void (__cdecl *fn_invraw)(short pid, short sid, unsigned short cnt, int flag);
typedef int (__cdecl *fn_invlockidx)(short pid);
static fn_take g_sidtake; static fn_dlgstart g_dlgstart; static fn_v15 g_dlgframe; static int *g_dlg_active;
static fn_showinv g_showinv; static fn_invdel g_invdel; static fn_invcreate g_invcreate; static fn_invmaxw g_invmaxw;
static fn_invraw g_invraw, g_invrem; static fn_invlockidx g_invlockidx; static BYTE *g_qfmlock, *g_infocus_fn; static short *g_hl_pid;
static fn_v15 o_gcnf;

/* items of an inventory, one entry per sid (slots added up); returns the count */
static int inv_read(int pid, short (*out)[2], int max)
{
    int i, k, n = 0;
    if (!g_invitem) return 0;
    for (i = 0; i <= 0x190; i++) {
        short sid = 0, cnt = 0; g_invitem((short)pid, (short)i, &sid, &cnt);
        if (sid <= 0 || cnt <= 0) continue;
        for (k = 0; k < n; k++) if (out[k][0] == sid) { out[k][1] = (short)(out[k][1] + cnt); break; }
        if (k == n && n < max) { out[n][0] = sid; out[n][1] = cnt; n++; }
    }
    return n;
}
static int inv_count_of(short (*l)[2], int n, short sid) { int k; for (k = 0; k < n; k++) if (l[k][0] == sid) return l[k][1]; return 0; }
static int inv_same(short (*a)[2], int na, short (*b)[2], int nb)
{
    int k; if (na != nb) return 0;
    for (k = 0; k < na; k++) if (inv_count_of(b, nb, a[k][0]) != a[k][1]) return 0;
    return 1;
}

/* ---- 0.16.6: the game's inventory command queue, and who has a body open ----
 * vital stInventoryAdd/Remove/Move/Lock queue a command (list at the "mov ecx, list" in stInventoryAdd, node:
 * +0 next, +8 command; command: +0 kind, +6 pid, +0x14 time limit) and svInventoryNewCommand runs them. A
 * lock (kind 1) waits up to 20 s for the owning machine's answer and holds back every later command for that
 * pid. Looking at a body (qfmPoint) locks it. On the guest nobody ever answers a lock of a host body, so the
 * guest's own changes and our updates of that body landed up to 20 s late - 0.16.5 then read the body too
 * early and sent the late changes again as new ones (the endless duplicates). Now the guest drops those
 * waits at once, and nothing is read or sent while commands for the body are still queued.
 * qfmLock keeps the two locked pids at game +0x7F5828 / +0x7F582C (player and body, either order). */
static BYTE **g_invq; static fn_v15 g_invnewcmd; static short *g_q5828, *g_q582c;
static int g_guest_hold, g_host_hold; static DWORD g_guest_hold_t;
static int g_tr_open, g_tr_pending, g_tr_trader, g_guest_trade, g_host_trade;   /* 0.16.9 shops */
static int inv_pending(int pid)
{
    BYTE *n; int k = 0;
    if (!g_invq || IsBadReadPtr(g_invq, 4)) return 0;
    for (n = *g_invq; n && k < 4000; k++) {
        BYTE *c;
        if (IsBadReadPtr(n, 12)) break;
        c = *(BYTE **)(n + 8);
        if (c && !IsBadReadPtr(c, 0x18) && *(short *)(c + 6) == (short)pid) return 1;
        n = *(BYTE **)n;
    }
    return 0;
}
static void inv_unstall(void)
{
    BYTE *n, *me = local_player(); int k = 0, cnt = 0, mp = me ? *(short *)(me + 0x14) : 0; static int logs;
    if (!g_invq || !g_invnewcmd || !g_cl_ent || IsBadReadPtr(g_invq, 4)) return;
    for (n = *g_invq; n && k < 4000; k++) {
        BYTE *c; int p;
        if (IsBadReadPtr(n, 12)) break;
        c = *(BYTE **)(n + 8);
        if (c && !IsBadWritePtr(c, 0x18) && *(int *)c == 1) {
            p = *(short *)(c + 6);
            if (p > 0 && p < 4096 && p != mp && g_cl_ent[p] && (!V.sv_ent[p] || V.sv_ent[p] == g_cl_ent[p]) && *(float *)(c + 0x14) > -1e29f) {
                *(float *)(c + 0x14) = -1e30f; cnt++;
                if (logs < 20) { logs++; logf("guest: dropped the game's 20 s lock wait on the host's object %d (nobody answers it here)", p); }
            }
        }
        n = *(BYTE **)n;
    }
    if (cnt) g_invnewcmd();
}
/* the body this machine has open (quick menu or search screen), 0 = none */
static int held_body(void)
{
    BYTE *me = local_player(); int mp = me ? *(short *)(me + 0x14) : -1, a, b;
    if (!g_q5828 || !g_q582c) return 0;
    a = *g_q5828; b = *g_q582c;
    if (a > 0 && a != mp) return a;
    if (b > 0 && b != mp) return b;
    return 0;
}
/* 0.16.7: a body is busy on the host while its screen has it (qfm), while it is still locked (LockMID: closing
 * releases the lock a moment later, and what is added meanwhile is lost when the lock copy is written back -
 * 0.16.6 "put 1 ... 0 now"), or while the game still has commands queued for it */
typedef int (__cdecl *fn_lockmid)(short pid);
static fn_lockmid g_lockmid; static int g_busy_mid;
static int stock_pid(int pid) { return pid >= 0x1000 && pid < 0x3000; }
#define K_TMONEY 19
#pragma pack(push, 1)
struct ext_tmoney { struct ext_hdr h; int npc, money, delta; };
#pragma pack(pop)
static fn_v15 g_restock_fn;
static int g_tr_money0, g_tm_pend, g_tm_tries; static DWORD g_tm_t; static struct ext_tmoney g_tm;
static int npc_money_ok(BYTE *e) { return e && !IsBadReadPtr(e, 12) && !IsBadWritePtr(e + 0x1014C, 4) && *(DWORD *)(e + 8) != 0x706C6179; }   /* 0.16.9: a vendor's stock (trader + 0x1000) */
static int host_trading(void);
struct ext_inv;
static int host_holds(int pid)
{
    if (*V.mode != 3 || pid <= 0) return 0;
    if (held_body() == pid) return 1;
    if (stock_pid(pid) && host_trading() == pid - 0x1000) return 1;   /* the host's own shop window has it */
    if (g_lockmid && (g_busy_mid = g_lockmid((short)pid)) != 0) return 2;
    if (inv_pending(pid)) return 3;
    return 0;
}

static int guest_trade_ack(struct ext_inv *m, int n);
static int guest_trade_rx(struct ext_inv *m);
static void host_send_tmoney(int npc);
/* ---- 0.16.5: the host owns every body's items ----
 * 0.16 sent the guest's whole list and the host copied it: a list made before the host's own changes put
 * taken items back (duplicates) or deleted items the host had put in, and while the guest's search screen
 * was open (up to 3 min) the guest never saw the host's changes. Now:
 *  - guest -> host K_INVDELTA (13): only what changed (sid, +count / -count), numbered; resent until acked.
 *  - host applies each numbered change once, takes only what is really there, and answers K_INVACK (14)
 *    with what it could NOT give; the guest removes that from its own player (it was already gone).
 *  - host -> guest K_INVDATA (9): the full list, sent whenever a body a guest looks at changes (live), and
 *    the guest brings its copy in line with it item by item (also while the search screen is open). */
#define K_INVDELTA 13
#define K_INVACK   14
struct inv_watch { int pid; DWORD t, lastseq, locked_since; int n, acklen; short it[INV_MAX][2]; struct ext_inv ack; };
typedef short (__cdecl *fn_invfetch)(short pid);
static fn_invfetch g_invfetch; static BYTE *g_lockmid_tab;
static struct inv_watch g_iw[8];
static void inv_host_send(int pid, short (*it)[2], int n)
{
    struct ext_inv r;
    memset(&r, 0, sizeof r); r.h.magic = SYNC_MAGIC; r.h.kind = K_INVDATA; r.h.seq = GetTickCount(); r.pid = pid;
    r.maxw = g_invmaxw ? g_invmaxw((short)pid) : 1000.0f;
    r.n = n; memcpy(r.it, it, n * sizeof r.it[0]);
    sync_send(1, &r, (int)((BYTE *)&r.it[n] - (BYTE *)&r));
}
static struct inv_watch *inv_watch_get(int pid)
{
    int i, old = 0; DWORD now = GetTickCount();
    for (i = 0; i < 8; i++) if (g_iw[i].pid == pid) { g_iw[i].t = now; return &g_iw[i]; }
    for (i = 0; i < 8; i++) if (!g_iw[i].pid) { old = i; break; } else if (now - g_iw[i].t > now - g_iw[old].t) old = i;
    memset(&g_iw[old], 0, sizeof g_iw[old]); g_iw[old].pid = pid; g_iw[old].t = now; g_iw[old].n = -1;
    return &g_iw[old];
}
static void inv_host_rx(BYTE *b, int n)
{
    struct ext_inv *m = (struct ext_inv *)b; static int logs; struct inv_watch *w;
    if (n < (int)((BYTE *)&m->it - b) || m->pid <= 0 || (m->pid < 4096 ? !V.sv_ent[m->pid] : !stock_pid(m->pid))) return;
    w = inv_watch_get(m->pid);
    if (m->h.kind == K_INVREQ) {
        if (stock_pid(m->pid)) host_send_tmoney(m->n);   /* 0.16.10: the vendor's cash too */
        if (host_holds(m->pid)) return;           /* 0.16.6: locked by the host's screen; pushed when closed */
        w->n = inv_read(m->pid, w->it, INV_MAX);
        inv_host_send(m->pid, w->it, w->n);
        if (logs++ < 30) logf("host: guest asked for the items of %d -> %d kinds sent", m->pid, w->n);
    } else if (m->h.kind == K_INVDELTA && g_invrem && (g_invraw || g_invadd)) {
        short have[INV_MAX][2]; int nh, k, nn = m->n, ns = 0, got = 0, put = 0, why;
        if (nn < 0 || nn > INV_MAX || n < (int)((BYTE *)&m->it[nn] - b)) return;
        if (w->acklen && m->h.seq <= w->lastseq) { if (m->h.seq == w->lastseq) sync_send(1, &w->ack, w->acklen); return; }   /* a resend */
        if ((why = host_holds(m->pid)) != 0) {    /* 0.16.6: the host's own screen has it locked; apply after */
            struct ext_inv bz; static int blogs; static DWORD since; static int since_pid;
            memset(&bz, 0, sizeof bz); bz.h.magic = SYNC_MAGIC; bz.h.kind = K_INVACK; bz.h.seq = m->h.seq; bz.pid = m->pid; bz.n = -1;
            sync_send(1, &bz, (int)((BYTE *)&bz.it - (BYTE *)&bz));
            if (since_pid != m->pid || !since) { since_pid = m->pid; since = GetTickCount(); }
            if (blogs++ < 40) logf("host: guest's change #%lu on body %d waits - %s", m->h.seq, m->pid,
                                   why == 1 ? "the host has that body open" : why == 2 ? "the body is still locked" : "the game is still busy with it");
            if (why == 2 && GetTickCount() - since > 8000 && blogs < 60) { blogs++; logf("host: body %d has been locked for %lu s (lock owner %d)", m->pid, (GetTickCount() - since) / 1000, g_busy_mid); }
            return;
        }
        nh = inv_read(m->pid, have, INV_MAX);
        memset(&w->ack, 0, sizeof w->ack); w->ack.h.magic = SYNC_MAGIC; w->ack.h.kind = K_INVACK; w->ack.h.seq = m->h.seq; w->ack.pid = m->pid;
        for (k = 0; k < nn; k++) {
            short sid = m->it[k][0]; int d = m->it[k][1], h = inv_count_of(have, nh, sid);
            if (sid <= 0 || !d) continue;
            if (d < 0) {
                int take = -d <= h ? -d : h;
                if (take > 0) { g_invrem((short)m->pid, sid, (unsigned short)take, 0); got += take; }
                if (take < -d && ns < INV_MAX) { w->ack.it[ns][0] = sid; w->ack.it[ns][1] = (short)(-d - take); ns++; }
            } else {
                if (g_invraw) g_invraw((short)m->pid, sid, (unsigned short)d, 0); else g_invadd((short)m->pid, sid, (unsigned short)d, 0);
                put += d;
            }
        }
        w->ack.n = ns; w->lastseq = m->h.seq; w->acklen = (int)((BYTE *)&w->ack.it[ns] - (BYTE *)&w->ack);
        sync_send(1, &w->ack, w->acklen);
        w->n = inv_read(m->pid, w->it, INV_MAX);
        if (!inv_pending(m->pid)) for (k = 0; k < nn; k++) {
            short sid = m->it[k][0]; int d = m->it[k][1];
            if (sid > 0 && d > 0 && inv_count_of(w->it, w->n, sid) < inv_count_of(have, nh, sid) + d)
                logf("host: WARNING item %d x%d put on body %d by the guest did not land (lock owner %d)", sid, d, m->pid, g_lockmid ? g_lockmid((short)m->pid) : -1);
        }
        inv_host_send(m->pid, w->it, w->n);
        if (logs++ < 80) logf("host: guest took %d / put %d items on %d (%d kinds before, %d now)%s", got, put, m->pid, nh, w->n,
                              ns ? " - some were already gone, the guest gives them back" : "");
    }
}
/* host, every frame: push the items of bodies a guest looked at in the last 4 minutes when they change */
static void inv_host_tick(void)
{
    static DWORD last; DWORD now = GetTickCount(); int i; short cur[INV_MAX][2];
    if (now - last < 250) return;
    last = now;
    for (i = 0; i < 8; i++) {
        struct inv_watch *w = &g_iw[i]; int nc;
        if (!w->pid) continue;
        if (now - w->t > 240000 || (!stock_pid(w->pid) && !V.sv_ent[w->pid])) { w->pid = 0; continue; }
        if (host_holds(w->pid) == 2 && held_body() != w->pid && !inv_pending(w->pid) && g_invfetch && g_lockmid_tab) {
            /* 0.16.7: locked with nobody using it - after 10 s release it, or every change would wait forever */
            if (!w->locked_since) w->locked_since = now;
            else if (now - w->locked_since > 10000) {
                short ix = g_invfetch((short)w->pid);
                if (ix > 0) {
                    short *mid = (short *)(g_lockmid_tab + ix * 0x64C);
                    logf("host: body %d stayed locked by machine %d for 10 s with nobody using it - released", w->pid, *mid);
                    *mid = 0;
                }
                w->locked_since = 0;
            }
        } else w->locked_since = 0;
        if (host_holds(w->pid)) continue;          /* 0.16.6: its contents are in the host's open screen */
        nc = inv_read(w->pid, cur, INV_MAX);
        if (w->n >= 0 && inv_same(cur, nc, w->it, w->n)) continue;
        memcpy(w->it, cur, nc * sizeof cur[0]); w->n = nc;
        inv_host_send(w->pid, cur, nc);
    }
}

/* ---- guest side ---- */
static int g_loot_pid, g_loot_open, g_loot_nbase, g_loot_have;
static DWORD g_loot_req_t, g_loot_until, g_loot_show_t, g_dseq, g_pend_seq, g_pend_t; static int g_pend_len, g_pend_tries;
static short g_loot_base[INV_MAX][2];      /* what the host last said / we last sent, for g_loot_pid */
static int g_loot_settle, g_loot_rereq, g_pend_busy;
static struct ext_inv g_pend;
static int action_of(BYTE *e)
{
    /* 0.16.2: the guest's copies of host objects may not carry the "usable" flag (+0x38 & 0x8000000) */
    if (!e || IsBadReadPtr(e, 0x940)) return -1;
    if (!g_pick_tried) pick_init();
    if (g_nactfn && !has_action_fn(e)) return -1;
    return (BYTE)((int (__fastcall *)(void *, void *))(*(void ***)e)[0x7C / 4])(e, NULL);
}
/* send the guest's changes on g_loot_pid (now vs base) as one numbered change */
static void loot_flush(void)
{
    short cur[INV_MAX][2]; int nc, k, nd = 0; static int logs;
    if (!g_loot_pid || !g_loot_have || g_pend_seq || g_loot_settle || !g_cl_ent[g_loot_pid] || inv_pending(g_loot_pid)) return;
    nc = inv_read(g_loot_pid, cur, INV_MAX);
    if (inv_same(cur, nc, g_loot_base, g_loot_nbase)) return;
    memset(&g_pend, 0, sizeof g_pend); g_pend.h.magic = SYNC_MAGIC; g_pend.h.kind = K_INVDELTA; g_pend.pid = g_loot_pid;
    if (!g_dseq) g_dseq = GetTickCount();
    g_pend.h.seq = ++g_dseq;
    for (k = 0; k < g_loot_nbase && nd < INV_MAX; k++) {
        int d = inv_count_of(cur, nc, g_loot_base[k][0]) - g_loot_base[k][1];
        if (d) { g_pend.it[nd][0] = g_loot_base[k][0]; g_pend.it[nd][1] = (short)d; nd++; }
    }
    for (k = 0; k < nc && nd < INV_MAX; k++)
        if (!inv_count_of(g_loot_base, g_loot_nbase, cur[k][0])) { g_pend.it[nd][0] = cur[k][0]; g_pend.it[nd][1] = cur[k][1]; nd++; }
    g_pend.n = nd; g_pend_len = (int)((BYTE *)&g_pend.it[nd] - (BYTE *)&g_pend);
    memcpy(g_loot_base, cur, nc * sizeof cur[0]); g_loot_nbase = nc;
    g_pend_seq = g_pend.h.seq; g_pend_t = GetTickCount(); g_pend_tries = 1;
    sync_send(0, &g_pend, g_pend_len);
    g_loot_until = GetTickCount() + 180000;
    if (logs++ < 60) logf("guest: changed %d kinds of items on the host's body %d, sent to the host (change #%lu)", nd, g_loot_pid, g_pend_seq);
}
static void loot_request(int pid, int open)
{
    struct ext_inv q; DWORD now = GetTickCount();
    if (pid != g_loot_pid) {
        loot_flush();
        g_loot_pid = pid; g_loot_have = 0; g_loot_open = 0; g_loot_req_t = 0; g_loot_nbase = 0; g_loot_settle = 0; g_loot_rereq = 0;
    }
    if (open) g_loot_open = 1;
    if (now - g_loot_req_t < 700) return;
    g_loot_req_t = now;
    memset(&q, 0, sizeof q); q.h.magic = SYNC_MAGIC; q.h.kind = K_INVREQ; q.h.seq = now; q.pid = pid;
    sync_send(0, &q, (int)((BYTE *)&q.it - (BYTE *)&q));
}
static void qfm_lock(int me, int target)
{
    BYTE *f = g_qfmlock;
    __asm {
        push esi
        mov eax, me
        mov esi, target
        call f
        pop esi
    }
}
static void loot_show(void)
{
    BYTE *me = local_player(), *c; int pid = g_loot_pid, own = 0;
    if (!me || !g_qfmlock || !g_showinv || pid <= 0) return;
    c = (BYTE *)g_cl_ent[pid];
    if (!c || IsBadWritePtr(c, 0x1A8)) return;
    proxy_on(pid);
    own = *(int *)(c + 0x1A4); *(int *)(c + 0x1A4) = 0;     /* lock it for THIS machine's own screen */
    qfm_lock(*(short *)(me + 0x14), pid);
    g_showinv(7, pid);
    *(int *)(c + 0x1A4) = own;
    proxy_off();
    g_loot_open = 2; g_loot_until = GetTickCount() + 180000; g_loot_show_t = GetTickCount();
    logf("guest: searching the host's body %d (%d kinds of items, lock index %d)", pid, g_loot_nbase, g_invlockidx ? g_invlockidx((short)pid) : -1);
}
static void inv_guest_rx(BYTE *b, int n)
{
    struct ext_inv *m = (struct ext_inv *)b; int k, nn = m->n, first; static int logs, alogs;
    short cur[INV_MAX][2]; int nc;
    if (n >= (int)((BYTE *)&m->it - b) && m->h.kind == K_INVACK && guest_trade_ack(m, n)) return;   /* 0.16.9 shop */
    if (n >= (int)((BYTE *)&m->it - b) && m->h.kind == K_INVACK && nn == -1) {   /* host: body busy, keep trying */
        if (g_pend_seq && m->h.seq == g_pend_seq) { if (!g_pend_busy) logf("guest: the host has body %d open, our change #%lu waits", m->pid, g_pend_seq); g_pend_busy = 1; g_pend_tries = 0; }
        return;
    }
    if (n < (int)((BYTE *)&m->it - b) || nn < 0 || nn > INV_MAX || n < (int)((BYTE *)&m->it[nn] - b)) return;
    if (m->h.kind == K_INVACK) {
        BYTE *me = local_player(); int mp = me ? *(short *)(me + 0x14) : 0, back = 0;
        if (!g_pend_seq || m->h.seq != g_pend_seq) return;
        g_pend_seq = 0; g_pend_busy = 0;
        for (k = 0; k < nn && mp > 0 && g_invrem; k++) {
            int have = g_invcount ? g_invcount((short)mp, m->it[k][0]) : m->it[k][1], r = m->it[k][1] < have ? m->it[k][1] : have;
            if (r > 0) { g_invrem((short)mp, m->it[k][0], (unsigned short)r, 0); back += r; }
        }
        if (nn && alogs++ < 40) logf("guest: %d items were already gone from the host's body %d - removed them from our player again", back, m->pid);
        if (m->pid == g_loot_pid) { g_loot_req_t = 0; loot_request(m->pid, 0); }   /* the list may have come before this answer */
        return;
    }
    if (m->h.kind == K_INVDATA && g_invraw && guest_trade_rx(m)) return;   /* 0.16.9: a vendor's stock we asked for */
    if (m->pid != g_loot_pid || !g_invraw) return;
    if (g_pend_seq) return;                            /* our own change is on its way; the host answers it */
    if (g_loot_settle || inv_pending(m->pid)) { g_loot_rereq = 1; return; }   /* 0.16.6: the game is still working on it */
    nc = inv_read(m->pid, cur, INV_MAX);
    if (g_loot_have && !inv_same(cur, nc, g_loot_base, g_loot_nbase)) return;   /* unsent change of ours: it goes first */
    first = !g_loot_have;
    if (first && g_loot_open != 2) {                   /* first time: build our copy from scratch */
        if (g_invdel) g_invdel((short)m->pid);
        if (g_invcreate) g_invcreate((short)m->pid, m->maxw > 0 ? m->maxw : 1000.0f);
        for (k = 0; k < nn; k++) if (m->it[k][0] > 0 && m->it[k][1] > 0) g_invraw((short)m->pid, m->it[k][0], (unsigned short)m->it[k][1], 0);
    } else {                                           /* bring our copy in line, item by item */
        for (k = 0; k < nc; k++) {
            int h = inv_count_of(m->it, nn, cur[k][0]);
            if (h < cur[k][1] && g_invrem) g_invrem((short)m->pid, cur[k][0], (unsigned short)(cur[k][1] - h), 0);
        }
        for (k = 0; k < nn; k++) {
            int c = inv_count_of(cur, nc, m->it[k][0]);
            if (m->it[k][0] > 0 && m->it[k][1] > c) g_invraw((short)m->pid, m->it[k][0], (unsigned short)(m->it[k][1] - c), 0);
        }
    }
    if (inv_pending(m->pid)) { g_loot_settle = 1; g_loot_nbase = nn; memcpy(g_loot_base, m->it, nn * sizeof m->it[0]); }   /* read it once it landed */
    else g_loot_nbase = inv_read(m->pid, g_loot_base, INV_MAX);   /* what really landed here, not what was asked */
    if (first) { if (logs++ < 30) logf("guest: got the items of the host's body %d (%d kinds)", m->pid, g_loot_nbase); }
    else if (!inv_same(cur, nc, g_loot_base, g_loot_nbase) && logs++ < 80)
        logf("guest: the host's body %d changed over there (%d -> %d kinds), updated here", m->pid, nc, g_loot_nbase);
    g_loot_have = 1;
    if (g_loot_open == 1 && !g_loot_settle) loot_show();
}
/* guest, every frame: send our changes, resend an unanswered one, keep the host watching this body */
static void loot_tick(void)
{
    static DWORD last; DWORD now = GetTickCount();
    if (g_pend_seq && now - g_pend_t > 700) {
        if (g_pend_tries++ < 15) { g_pend_t = now; sync_send(0, &g_pend, g_pend_len); }
        else { logf("guest: the host never answered change #%lu on body %d", g_pend_seq, g_pend.pid); g_pend_seq = 0; }
    }
    if (!g_loot_pid || now - last < 200) return;
    last = now;
    if (!g_cl_ent[g_loot_pid]) { g_loot_pid = 0; g_loot_open = 0; g_loot_have = 0; return; }   /* the body is gone */
    if (!g_loot_have) return;
    if (g_loot_show_t && now - g_loot_show_t > 1500) {
        static int logs; g_loot_show_t = 0;
        if (logs++ < 10) logf("guest: body %d search screen: lock index %d, %d kinds of items here", g_loot_pid, g_invlockidx ? g_invlockidx((short)g_loot_pid) : -1, g_loot_nbase);
    }
    if (g_loot_settle && !inv_pending(g_loot_pid)) {
        g_loot_nbase = inv_read(g_loot_pid, g_loot_base, INV_MAX); g_loot_settle = 0;
        if (g_loot_open == 1) loot_show();
    }
    if (g_loot_rereq && !g_loot_settle && !g_pend_seq && !inv_pending(g_loot_pid)) { g_loot_rereq = 0; g_loot_req_t = 0; loot_request(g_loot_pid, 0); }
    loot_flush();
    if (g_loot_open == 2 && now - g_loot_req_t > 20000) loot_request(g_loot_pid, 0);   /* keeps the host pushing */
    if (g_loot_open == 2 && now > g_loot_until) g_loot_open = 0;
}

static void guest_talk(int pid, int sid)
{
    int m = *V.mode, r;
    if (!g_dlgstart) return;
    *V.mode = 1; r = g_dlgstart(sid, pid, 0); *V.mode = m;
    logf("guest: talking to the host's NPC %d (sid %d): %s", pid, sid, r ? "dialog started" : "the game refused (busy / no dialog)");
}

static int qfm_blocked(int pid);
static void __cdecl guest_use_nosv(int pid, BYTE *pl)
{
    BYTE *e; int code, sid; static int logs, last_pid; static DWORD last_t; char nm[5]; DWORD now = GetTickCount();
    if (*V.mode != 4 || pid <= 0 || pid >= 4096) return;
    e = (BYTE *)g_cl_ent[pid];
    code = action_of(e);
    if (code < 0) { if (logs++ < 40) logf("guest: use on host pid %d - no object", pid); return; }
    if (*(DWORD *)(e + 8) == 0x706C6179) return;     /* not the other player */
    if (pid == last_pid && now - last_t < 1200) return;      /* one key press arrives on several frames */
    last_pid = pid; last_t = now;
    sid = *(int *)(e + 0x8EC);
    tname(*(DWORD *)(e + 8), nm);
    if (logs++ < 40) logf("guest: use on host object %d (%s), action %d, sid %d", pid, nm, code, sid);
    if (code == 15 && g_opentaxi && g_taxi_fn) { logf("guest: taxi stand -> opening the taxi map here"); g_opentaxi(); return; }
    if (!g_interact_on) return;
    if ((code == 1 || code == 12) && g_sidtake && pl) {
        g_sidtake(pl, NULL, pid, sid);                       /* -> msg 0x78 to the host, item comes back as 0x79 */
        logf("guest: asked the host for item %d (sid %d)", pid, sid);
    } else if (code == 2) {
        if (qfm_blocked(pid)) return;
        if (g_loot_pid == pid && g_loot_have) { g_loot_open = 1; loot_show(); } else loot_request(pid, 1);
    } else if (code == 3) guest_talk(pid, sid);
    else if (code == 5 || code == 6 || code == 8) {           /* 0.16.22: drive it through the host's own vehicle code */
        if (ncar_on() && is_host_car(pid)) { if (code == 6) aprint("car: the trunk of a host car opens on the host only"); else ncar_request(pid, 2); }
        else if (logs < 60) logf("guest: the host's vehicle %d cannot be used (share_cars=0?)", pid);
    }
}
static __declspec(naked) void sm_nosv_stub(void)
{
    __asm {
        pushad
        push ebp
        push eax
        call guest_use_nosv
        add esp, 8
        popad
        jmp dword ptr [g_sm_exit]
    }
}

/* SetInfocusPID (single call site +0x6A40A): my_trace may put the looked-at host object into sv_ent; clear it */
/* 0.16.2 look-at picker for host objects. Single player finds bodies, items and NPCs with the PHYSICS trace
 * (rigid body -> pid); the guest's copies of host objects have no rigid body in the guest's world (that is
 * also why the guest walks through host cars), so nothing was ever found. Doors work because the guest has
 * its own door. Here: the same camera ray SetTargetPID uses (clGetEntityViewParams -> MatrixForCamera(-a0,-a1,0)
 * x (0,0,1)), tested against every host object whose vtable +0x7C is a real GetActionID, nearest hit within
 * use range wins. */
typedef int (__cdecl *fn_viewp)(int pid, float *pos, float *ang);
typedef void (__cdecl *fn_matcam)(float *m, float a, float b, float c);
static fn_viewp g_viewp; static fn_matcam g_matcam; static void *g_actfn[24];
static void pick_init(void)
{
    static const char *gn[] = { "?GetActionID@t_bird@@UAEEXZ","?GetActionID@t_bomb@@UAEEXZ","?GetActionID@t_car@@UAEEXZ",
        "?GetActionID@t_cow@@UAEEXZ","?GetActionID@t_creature@@UAEEXZ","?GetActionID@t_dog@@UAEEXZ","?GetActionID@t_fish@@UAEEXZ",
        "?GetActionID@t_helicopter@@UAEEXZ","?GetActionID@t_jaguar@@UAEEXZ","?GetActionID@t_mhitman@@UAEEXZ","?GetActionID@t_npc@@UAEEXZ",
        "?GetActionID@t_placeitem@@UAEEXZ","?GetActionID@t_plane@@UAEEXZ","?GetActionID@t_robot@@UAEEXZ","?GetActionID@t_snake@@UAEEXZ",
        "?GetActionID@t_spaceswitcher@@UAEEXZ","?GetActionID@t_vulcan@@UAEEXZ","?GetActionID@t_walkunit@@UAEEXZ" };
    HMODULE g = GetModuleHandleA("game.dll"), v = GetModuleHandleA("vital.dll"); int i; void *f;
    g_pick_tried = 1;
    for (i = 0; i < (int)(sizeof gn / sizeof *gn); i++) if ((f = (void *)GetProcAddress(g, gn[i])) != NULL) g_actfn[g_nactfn++] = f;
    if ((f = (void *)GetProcAddress(v, "?GetActionID@t_model@@UAEEXZ")) != NULL) g_actfn[g_nactfn++] = f;
    if ((f = (void *)GetProcAddress(v, "?GetActionID@t_animdoor@@UAEEXZ")) != NULL) g_actfn[g_nactfn++] = f;
    g_viewp = (fn_viewp)GetProcAddress(v, "clGetEntityViewParams");
    if (!g_viewp) g_viewp = (fn_viewp)GetProcAddress(v, "?clGetEntityViewParams@@YAHHQAM0@Z");
    g_matcam = (fn_matcam)GetProcAddress(v, "?MatrixForCamera@@YAXQAY03MMMM@Z");
    logf("guest: look-at picker %s (%d action functions, view %p, camera %p)", g_viewp && g_matcam && g_nactfn ? "on" : "OFF",
         g_nactfn, (void *)g_viewp, (void *)g_matcam);
}
static int has_action_fn(BYTE *e)
{
    void *f; int i;
    if (IsBadReadPtr(e, 0x940) || IsBadReadPtr(*(void **)e, 0x80)) return 0;
    f = (*(void ***)e)[0x7C / 4];
    for (i = 0; i < g_nactfn; i++) if (g_actfn[i] == f) return 1;
    return 0;
}
static int pick_host_object(BYTE *pl)
{
    /* 0.16.3: the view call goes through the player's vcall +0x44, which may write more than 3 floats (the game's
     * own callers pass 6- and 8-float buffers); 0.16.2's 3-float buffers let it overwrite this function's stack */
    float A[32], B[32], M[32], d[3], len, bestt = 1e9f; int p, best = 0, k;
    static int on = -1;
    if (on < 0) on = GetPrivateProfileIntA("coop", "client_lookat_picker", 1, g_ini);
    if (!on || !*((BYTE *)GetModuleHandleA(NULL) + 0xDE3928)) return 0;      /* only once the world is loaded */
    if (!g_pick_tried) pick_init();
    if (!g_viewp || !g_matcam || !g_nactfn || !g_cl_ent || !g_cl_ent[*(short *)(pl + 0x14)]) return 0;
    memset(A, 0, sizeof A); memset(B, 0, sizeof B); memset(M, 0, sizeof M);
    g_viewp(*(short *)(pl + 0x14), A, B);
    if (!(B[0] > -1000.0f && B[0] < 1000.0f && B[1] > -1000.0f && B[1] < 1000.0f) || !(A[0] > -1e7f && A[0] < 1e7f)) return 0;
    g_matcam(M, -B[0], -B[1], 0.0f);
    d[0] = M[2]; d[1] = M[6]; d[2] = M[10];
    len = (float)sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (len < 0.01f) return 0;
    for (k = 0; k < 3; k++) d[k] /= len;
    for (p = 1; p <= 0xC00; p++) {
        BYTE *c = (BYTE *)g_cl_ent[p]; DWORD t; float *o, h, r, best_perp = 1e9f; int s, a;
        if (!c || V.sv_ent[p] || IsBadReadPtr(c, 0x40)) continue;
        t = *(DWORD *)(c + 8);
        if (t == 0x706C6179) continue;
        o = (float *)(c + 0x20);
        { float vx = o[0] - A[0], vy = o[1] - A[1], vz = o[2] - A[2]; if (vx * vx + vy * vy + vz * vz > 400.0f * 400.0f) continue; }
        h = dedupe_type(t) ? 170.0f : 40.0f; r = dedupe_type(t) ? 40.0f : 45.0f;
        for (s = 0; s < 3; s++) {          /* feet, middle, top of the object (y is up) */
            float q[3], tt, pp; q[0] = o[0] - A[0]; q[1] = o[1] + h * s * 0.5f - A[1]; q[2] = o[2] - A[2];
            tt = q[0] * d[0] + q[1] * d[1] + q[2] * d[2];
            if (tt < 10.0f || tt > 260.0f) continue;
            pp = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] - tt * tt;
            if (pp < r * r && pp < best_perp) { best_perp = pp; if (tt < bestt) { if (!has_action_fn(c)) break; a = action_of(c);
                if (a == 1 || a == 2 || a == 3 || a == 12) { bestt = tt; best = p; } break; } }
        }
    }
    return best;
}

/* 0.16.2: SetInfocusPID drops a LIVING unit found by the bullet-ray trace (IsUnitInClass(pid,2) and state
 * +0x938 != 0xA -> infocus 0); in single player living NPCs are found by the physics trace instead, but the
 * guest's copies of host NPCs have no rigid body there. So a host NPC the ray found is kept in focus here. */
static void __cdecl infocus_post(BYTE *pl)
{
    static int last, logs; int cur, t = g_trace_pid;
    g_trace_pid = 0;
    if (*V.mode == 4 && g_interact_on && pl && pl == local_player() && !IsBadWritePtr(pl + 0x1A138, 4)) {
        cur = *(int *)(pl + 0x1A138);
        if (cur == 0 && t > 0 && t < 4096 && g_cl_ent[t]) {
            int a = action_of((BYTE *)g_cl_ent[t]);
            if (a == 1 || a == 2 || a == 3 || a == 12) { *(int *)(pl + 0x1A138) = t; cur = t; }
        }
        if (cur == 0 && (t = pick_host_object(pl)) > 0) { *(int *)(pl + 0x1A138) = t; cur = t; }
        if (cur != last) {
            last = cur;
            if (cur > 0 && cur < 4096 && logs < 60) {
                BYTE *e = V.sv_ent[cur] ? (BYTE *)V.sv_ent[cur] : (BYTE *)g_cl_ent[cur]; char nm[5] = "-";
                logs++;
                if (e && !IsBadReadPtr(e, 0x940)) {
                    tname(*(DWORD *)(e + 8), nm);
                    logf("guest: looking at %d (%s%s) action %d, usable flag %d, state %d, sid %d",
                         cur, nm, g_cl_ent[cur] == (void *)e ? ", host's" : ", ours", action_of(e),
                         (*(DWORD *)(e + 0x38) & 0x8000000) ? 1 : 0, *(int *)(e + 0x938), *(int *)(e + 0x8EC));
                }
            }
        }
    }
    proxy_off();
}
static __declspec(naked) void infocus_stub(void)
{
    __asm {
        push ecx
        call dword ptr [g_infocus_fn]
        pop ecx
        pushad
        push ecx
        call infocus_post
        add esp, 4
        popad
        ret
    }
}
/* gamecodeNewFrame (call +0x13EE8): the HUD prompt for the looked-at object, and the body prefetch */
static void __cdecl my_gcnf(void)
{
    BYTE *me; int t = 0;
    if (*V.mode != 4 || !g_interact_on) { o_gcnf(); return; }
    me = local_player();
    if (me && !IsBadReadPtr(me + 0x1A138, 4)) t = *(int *)(me + 0x1A138);
    if (t > 0 && t < 4096 && !V.sv_ent[t] && g_cl_ent[t]) {
        if (action_of((BYTE *)g_cl_ent[t]) == 2 && (t != g_loot_pid || (g_loot_open != 2 && GetTickCount() - g_loot_req_t > 5000))) loot_request(t, 0);
        proxy_on(t);
    }
    if (g_hl_pid) proxy_on(*g_hl_pid);
    o_gcnf();
    proxy_off();
}
/* guest, every frame (world_sync_tick) */
static void interact_tick(void)
{
    if (!g_interact_on) return;
    if (g_dlg_active && *g_dlg_active && g_dlgframe) { int m = *V.mode; *V.mode = 1; g_dlgframe(); *V.mode = m; }
    inv_unstall();
    loot_tick();
}
static void install_016(BYTE *g, int host)
{
    HMODULE v = GetModuleHandleA("vital.dll"); DWORD old; int ok_fo = 0, ok_gc = 0, ok_tr = 0;
    g_invmaxw = (fn_invmaxw)GetProcAddress(v, "stInventoryGetMaxWeight");
    if (!g_invmaxw) g_invmaxw = (fn_invmaxw)GetProcAddress(v, "?stInventoryGetMaxWeight@@YAMF@Z");
    g_invrem = (fn_invraw)GetProcAddress(v, "stInventoryRemove");
    if (!g_invrem) g_invrem = (fn_invraw)GetProcAddress(v, "?stInventoryRemove@@YAXFFGH@Z");
    g_invraw = (fn_invraw)GetProcAddress(v, "?stInventoryAddRaw@@YAXFFGH@Z");
    if (host) { logf("0.16: host answers guests' body searches (remove %p, max weight %p)", (void *)g_invrem, (void *)g_invmaxw); return; }
    g_interact_on = GetPrivateProfileIntA("coop", "client_interact", 1, g_ini);
    if (!g_interact_on) { logf("0.16: guest interactions with host objects off (client_interact=0)"); return; }
    g_sidtake = (fn_take)GetProcAddress((HMODULE)g, "?SidActionTake@t_player@@QAEXHH@Z");
    g_dlgstart = (fn_dlgstart)GetProcAddress((HMODULE)g, "?dlgStart@@YAHHHH@Z");
    g_showinv = (fn_showinv)GetProcAddress((HMODULE)g, "?msgShowInventory@@YAXHH@Z");
    if (g[0xAA930] == 0xA1 && g[0xAA935] == 0x8B && g[0xAA936] == 0x00 && g[0xAA937] == 0x81) g_dlgframe = (fn_v15)(g + 0xAA930);
    if (g[0xA957D] == 0x89 && g[0xA957E] == 0x2D && *(DWORD *)(g + 0xA957F) == (DWORD)(g + 0x7F56EC)) g_dlg_active = (int *)(g + 0x7F56EC);
    if (g[0xC00A0] == 0x57 && g[0xC00A1] == 0x8B && g[0xC00A2] == 0x3D) g_qfmlock = g + 0xC00A0;
    if (g[0xED9E] == 0x66 && g[0xED9F] == 0xA1) g_hl_pid = *(short **)(g + 0xEDA0);
    g_invdel = (fn_invdel)GetProcAddress(v, "?stInventoryDelete@@YAXF@Z");
    g_invcreate = (fn_invcreate)GetProcAddress(v, "?stInventoryCreate@@YAXFM@Z");
    g_invraw = (fn_invraw)GetProcAddress(v, "?stInventoryAddRaw@@YAXFFGH@Z");
    g_invlockidx = (fn_invlockidx)GetProcAddress(v, "?stInventoryGetLockIndex@@YAHF@Z");
    /* tradeStart (+0xC9290): "cmp eax,1 / jne out" -> also trade when the guest's dialog asks for it */
    if (!memcmp(g + 0xC929F, "\x83\xF8\x01\x75\x71", 5)) {
        VirtualProtect(g + 0xC92A2, 2, PAGE_EXECUTE_READWRITE, &old); g[0xC92A2] = 0x90; g[0xC92A3] = 0x90; VirtualProtect(g + 0xC92A2, 2, old, &old);
        ok_tr = 1;
    }
    if (patch_call_keep(g + 0x13EE8, (void *)my_gcnf, (void **)&o_gcnf)) ok_gc = 1;
    g_infocus_fn = g + 0x6E0C0;
    if (patch_call(g + 0x6A40A, g + 0x6E0C0, (void *)infocus_stub)) ok_fo = 1;
    if (!ok_fo) { g_interact_on = 0; logf("0.16: SetInfocusPID call site differs - guest interactions OFF (would crash on bodies)"); return; }
    logf("0.16: guest interactions on: prompt %d, take %p, talk %p/%p (active flag %p), trade %d, search body %p/%p/%p/%p",
         ok_gc, (void *)g_sidtake, (void *)g_dlgstart, (void *)g_dlgframe, (void *)g_dlg_active, ok_tr,
         (void *)g_qfmlock, (void *)g_showinv, (void *)g_invcreate, (void *)g_invraw);
}


/* ==== 0.16.1 =============================================================================================
 * a) NPCs only ever fought the host. Host AI (t_mhitman::UpdateEnemyInfo +0x48950) walks the enemy sides
 *    (sideGetEnemyUnit; the guest IS on the player side since 0.14.5) and keeps a unit only if
 *    vcall +0xF8 IsSensible (t_unit +0x94500: rigid body +0x928 present and its flags +8 without bit 8)
 *    and then IsEnemyVisibleIn (+0x158) from the unit's position +0x20. On the host the guest's player is a
 *    server object (sv) the host does not simulate - the guest moves its own copy (cl). Host, every frame:
 *    keep the sv object at the cl position, and IsSensible says yes for a living guest player that has a
 *    rigid body (t_player vtable slot +0xF8). Logged every 10 s so we can see which test failed.
 * b) Which host NPCs the guest does not have: every 30 s the guest sends the set of host pids it has
 *    (kind 11, bitmap); the host lists its actors missing there, with distance and net flags. */
#define K_HAVE 11
#pragma pack(push, 1)
struct ext_have { struct ext_hdr h; BYTE bits[512]; };
#pragma pack(pop)
typedef int (__fastcall *fn_sensible)(void *self, void *edx);
static fn_sensible o_sensible; static int g_sens_on, g_sens_forced; static BYTE *g_game_base;
static int is_guest_player(BYTE *e)
{
    return is_play(e) && !IsBadReadPtr(e, 0x940) && *(int *)(e + 0x1A4) > 0 && *(int *)(e + 0x938) != 0xA;
}
static int __fastcall my_sensible(void *self, void *edx)
{
    BYTE *e = (BYTE *)self, *rb; int r = o_sensible(self, edx);
    if (r || !g_sens_on || *V.mode != 3 || !is_guest_player(e)) return r;
    rb = *(BYTE **)(e + 0x928);
    if (!rb || IsBadReadPtr(rb, 0x10)) {
        /* 0.16.2: the host's copy of a guest player never gets a rigid body. The only users of a TARGET's
         * IsSensible in the AI are the two calls in UpdateEnemyInfo (t_mhitman +0x48950..+0x49350, t_robot
         * +0x76800..+0x77240), and they do not touch its rigid body afterwards: say yes there only. */
        BYTE *ra = (BYTE *)_ReturnAddress(), *g = g_game_base;
        if (!g || !((ra >= g + 0x48950 && ra < g + 0x49350) || (ra >= g + 0x76800 && ra < g + 0x77240))) return 0;
    }
    g_sens_forced++;
    return 1;
}
static void host_guest_ai_tick(void)
{
    static DWORD last_scan, last_log; static int pids[8], np, logs; DWORD now = GetTickCount(); int i;
    if (now - last_scan > 1000) {
        int p; last_scan = now; np = 0;
        for (p = 1; p < 4096 && np < 8; p++) if (is_guest_player((BYTE *)V.sv_ent[p])) pids[np++] = p;
    }
    for (i = 0; i < np; i++) {
        BYTE *sv = (BYTE *)V.sv_ent[pids[i]], *cl = g_cl_ent ? (BYTE *)g_cl_ent[pids[i]] : NULL, *rb;
        float d[3], dd = -1; int k, moved = 0;
        if (!is_guest_player(sv)) continue;
        if (is_play(cl) && cl != sv && !IsBadReadPtr(cl, 0x30)) {
            for (k = 0; k < 3; k++) d[k] = ((float *)(cl + 0x20))[k] - ((float *)(sv + 0x20))[k];
            dd = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
            if (dd > 30.0f * 30.0f && dd < 1e12f) { move_ent(sv, d); moved = 1; }
        }
        if (now - last_log > 10000 && logs < 40) {
            rb = *(BYTE **)(sv + 0x928);
            logf("host: guest player %d for NPC AI: sv-cl distance %.0f%s, rigid body %p flags %02X, sensible %d (forced %d so far), side byte %d, state %d",
                 pids[i], dd >= 0 ? (float)sqrt(dd) : -1.0f, moved ? " -> moved sv to the guest's position" : "", (void *)rb,
                 rb && !IsBadReadPtr(rb, 12) ? rb[8] : 0xFF, o_sensible ? o_sensible(sv, NULL) : -1, g_sens_forced,
                 sv[0xAFC], *(int *)(sv + 0x938));
            logs++;
        }
    }
    if (now - last_log > 10000) last_log = now;
}
static void host_have_rx(BYTE *b, int n)
{
    struct ext_have *m = (struct ext_have *)b; static int logs; int p, miss = 0, shown = 0, o = 0, gp = 0; char line[1400], nm[5];
    float *gpos = NULL;
    if (n < (int)sizeof *m || logs >= 12) return;
    for (p = 1; p < 4096; p++) if (is_guest_player((BYTE *)V.sv_ent[p])) { gp = p; gpos = (float *)((BYTE *)V.sv_ent[p] + 0x20); break; }
    line[0] = 0;
    for (p = 1; p <= 0xC00; p++) {
        BYTE *e = (BYTE *)V.sv_ent[p]; DWORD t; float dist = -1;
        if (!e || IsBadReadPtr(e, 0x40)) continue;
        t = *(DWORD *)(e + 8);
        if (t == 0x706C6179 || !dedupe_type(t) || (m->bits[p >> 3] & (1 << (p & 7)))) continue;
        miss++;
        if (shown < 15 && o < (int)sizeof line - 90) {
            if (gpos) { float dx = ((float *)(e + 0x20))[0] - gpos[0], dz = ((float *)(e + 0x20))[2] - gpos[2]; dist = (float)sqrt(dx * dx + dz * dz); }
            tname(t, nm);
            o += _snprintf(line + o, sizeof line - o - 1, " %d %s d=%.0f net=%02X/%02X bit=%02X;", p, nm, dist, e[0x39], e[0x3A], V.sv_bits ? V.sv_bits[p * 31 + 1] : 0xFF);
            shown++;
        }
    }
    line[o > 0 ? o : 0] = 0;
    logs++;
    logf("npcs: host actors the guest does NOT have: %d (guest player %d):%s", miss, gp, line);
}
static void guest_have_tick(void)
{
    static DWORD last, start; static int sent; DWORD now = GetTickCount(); struct ext_have m; int p;
    if (!start) start = now;
    if (sent >= 12 || now - start < 20000 || now - last < 30000 || !g_cl_ent) return;
    last = now; sent++;
    memset(&m, 0, sizeof m); m.h.magic = SYNC_MAGIC; m.h.kind = K_HAVE; m.h.seq = now;
    for (p = 1; p <= 0xC00; p++) if (g_cl_ent[p] && !V.sv_ent[p]) m.bits[p >> 3] |= (BYTE)(1 << (p & 7));
    sync_send(0, &m, sizeof m);
}
static void install_0161(BYTE *g, int host)
{
    DWORD old; void **slot = (void **)(g + 0xEB3B8 + 0xF8);
    g_game_base = g;
    if (!host) return;
    g_sens_on = GetPrivateProfileIntA("coop", "npcs_target_guest", 1, g_ini);
    if (g_sens_on && *slot == (void *)(g + 0x94500) && g[0x94500] == 0x8B && g[0x94501] == 0x81) {
        o_sensible = (fn_sensible)*slot;
        VirtualProtect(slot, 4, PAGE_READWRITE, &old); *slot = (void *)my_sensible; VirtualProtect(slot, 4, old, &old);
        logf("host: NPC AI sees guest players (t_player IsSensible hooked, sv position follows the guest)");
    } else logf("host: t_player IsSensible slot differs (%p), guest targeting hook not installed", *slot);
}

/* ==== 0.16.4 =============================================================================================
 * A dead host NPC still said "talk" on the guest. The game's own GetActionID (t_mhitman +0x514F0,
 * t_npc +0x5C970, t_walkunit +0xA14F0) answers 2 = search body when the state +0x938 is 0xA (dead), but the
 * guest's copy of a host NPC never gets that state. The host now sends the set of its dead actors
 * (kind 12, bitmap by pid, every 500 ms), and on the guest those three functions answer 2 for a host copy
 * in that set - so the HUD box, the quick menu and the use key all treat it as a body. */
#define K_DEAD 12
static int g_dead_on;
#pragma pack(push, 1)
struct ext_dead { struct ext_hdr h; BYTE bits[512]; int hold, trade; };
#pragma pack(pop)
typedef BYTE (__fastcall *fn_act)(void *self, void *edx);
static BYTE g_dead_bits[512]; static int g_dead_have, g_dead_hits; static fn_act o_act[3];
static int dead_copy(BYTE *e)
{
    int p;
    if (!g_dead_have || *V.mode != 4 || !e || !g_cl_ent) return 0;
    p = *(short *)(e + 0x14);
    return p > 0 && p < 4096 && g_cl_ent[p] == (void *)e && (g_dead_bits[p >> 3] & (1 << (p & 7)));
}
static BYTE __fastcall my_act0(void *e, void *edx) { if (dead_copy((BYTE *)e)) { g_dead_hits++; return 2; } return o_act[0](e, edx); }
static BYTE __fastcall my_act1(void *e, void *edx) { if (dead_copy((BYTE *)e)) { g_dead_hits++; return 2; } return o_act[1](e, edx); }
static BYTE __fastcall my_act2(void *e, void *edx) { if (dead_copy((BYTE *)e)) { g_dead_hits++; return 2; } return o_act[2](e, edx); }
static void dead_guest_rx(BYTE *b, int n)
{
    struct ext_dead *m = (struct ext_dead *)b; static int logs; int p, c = 0;
    if (n < (int)sizeof *m) return;
    g_host_hold = m->hold; g_host_trade = m->trade;
    if (!g_dead_on) return;
    if (memcmp(g_dead_bits, m->bits, sizeof g_dead_bits) || !g_dead_have) {
        memcpy(g_dead_bits, m->bits, sizeof g_dead_bits);
        for (p = 1; p < 4096; p++) if (g_dead_bits[p >> 3] & (1 << (p & 7))) c++;
        if (logs++ < 30) logf("guest: host says %d of its NPCs are dead (shown as bodies here, %d prompts changed so far)", c, g_dead_hits);
    }
    g_dead_have = 1;
}
static void host_dead_tick(void)
{
    static DWORD last; static struct ext_dead m; DWORD now = GetTickCount(); int p;
    if (now - last < 500) return;
    last = now;
    memset(&m, 0, sizeof m); m.h.magic = SYNC_MAGIC; m.h.kind = K_DEAD; m.h.seq = now;
    for (p = 1; p < 4096; p++) {
        BYTE *e = (BYTE *)V.sv_ent[p]; DWORD t;
        if (!e || IsBadReadPtr(e, 0x940)) continue;
        t = *(DWORD *)(e + 8);
        if (t == 0x706C6179 || !dedupe_type(t)) continue;
        if (g_dead_on && *(int *)(e + 0x938) == 0xA) m.bits[p >> 3] |= (BYTE)(1 << (p & 7));
    }
    m.hold = held_body(); m.trade = host_trading();
    sync_send(1, &m, sizeof m);
}
static int hook_act(BYTE *g, int i, DWORD off, int len, const BYTE *want, void *fn)
{
    BYTE *f = g + off, *tr; DWORD old; int k;
    for (k = 0; k < len; k++) if (f[k] != want[k]) return 0;
    tr = (BYTE *)VirtualAlloc(NULL, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tr) return 0;
    memcpy(tr, f, len); tr[len] = 0xE9; *(DWORD *)(tr + len + 1) = (DWORD)((f + len) - (tr + len + 5));
    o_act[i] = (fn_act)tr;
    VirtualProtect(f, len, PAGE_EXECUTE_READWRITE, &old);
    f[0] = 0xE9; *(DWORD *)(f + 1) = (DWORD)((BYTE *)fn - (f + 5));
    for (k = 5; k < len; k++) f[k] = 0x90;
    VirtualProtect(f, len, old, &old);
    FlushInstructionCache(GetCurrentProcess(), f, len);
    return 1;
}
static void install_0164(BYTE *g, int host)
{
    static const BYTE mov938[6] = { 0x8B, 0x81, 0x38, 0x09, 0x00, 0x00 }, cmp938[7] = { 0x83, 0xB9, 0x38, 0x09, 0x00, 0x00, 0x0A };
    int a, b, c;
    g_dead_on = GetPrivateProfileIntA("coop", "dead_npcs_lootable", 1, g_ini);
    if (!g_dead_on) { logf("0.16.4: dead host NPCs as bodies on the guest off (dead_npcs_lootable=0)"); return; }   /* the packet itself still goes out (0.16.6) */
    if (host) { logf("0.16.4: host sends its dead NPCs to guests"); return; }
    a = hook_act(g, 0, 0x514F0, 6, mov938, (void *)my_act0);
    b = hook_act(g, 1, 0x5C970, 6, mov938, (void *)my_act1);
    c = hook_act(g, 2, 0xA14F0, 7, cmp938, (void *)my_act2);
    logf("0.16.4: guest shows dead host NPCs as bodies (GetActionID hooks: mhitman %d, npc %d, walkunit %d)", a, b, c);
}

/* ==== 0.16.6 =============================================================================================
 * a) One player per body at a time (as the original multiplayer did with its inventory locks): the host
 *    sends the body it has open (in the K_DEAD packet), the guest sends its own (K_HOLD 15). qfmPoint (the
 *    quick menu that opens when you look at a body) and the full search screen refuse a body the other
 *    player has open; if both look at once the host keeps it.
 * b) Host NPCs out of place on the guest (tracers from an "invisible" shooter): every second the host sends
 *    where its NPCs near a guest really are (K_APOS 16); a guest copy more than 3 m away is moved there.
 * c) Sleeping on the guest stayed black: sleepNewFrame (fade back in, add the slept hours) sits in the
 *    gameNewFrame block that only runs in stMode 1/2, so it never ran on the guest. The guest runs it now
 *    and tells the host how long it slept (K_SLEEP 17) so the shared clock moves for both.
 * d) Any other fade to black the guest never comes back from (the fade in is often server-only code):
 *    20 s after a fade out with no fade in, no dialog and no sleep running, the guest fades back in. */
#define K_HOLD  15
#define K_APOS  16
#define K_SLEEP 17
#define APOS_MAX 96
#pragma pack(push, 1)
struct ext_hold { struct ext_hdr h; int pid, trade; };
struct ext_apos { struct ext_hdr h; int n; struct { short pid; float p[3]; } e[APOS_MAX]; };
struct ext_sleep { struct ext_hdr h; float secs; };
#pragma pack(pop)
static BYTE *g_qfmpoint_ret, *g_sm_done, *g_qfmlock_fn; static int g_qb, g_qb2, g_pos_on, g_sleep_share;
static fn_v15 g_sleep_fn; static float *g_sleep_t, *g_sleep_secs;
static int qfm_blocked(int pid)
{
    static DWORD last_msg; int b = 0; DWORD now = GetTickCount();
    if (pid <= 0 || pid >= 4096) return 0;
    if (*V.mode == 3) b = g_guest_hold == pid && now - g_guest_hold_t < 2500 && held_body() != pid;
    else if (*V.mode == 4) b = g_host_hold == pid;
    if (b && now - last_msg > 4000) {
        static int logs; last_msg = now;
        aprint("The other player is searching this body.");
        if (logs++ < 20) logf("%s: body %d is open on the other machine - not opened here", *V.mode == 3 ? "host" : "guest", pid);
    }
    return b;
}
static int __cdecl qfm_block_c(int pid) { return qfm_blocked(pid); }
static __declspec(naked) void qfmpoint_stub(void)
{
    __asm {
        pushad
        push eax
        call qfm_block_c
        add esp, 4
        mov g_qb, eax
        popad
        cmp g_qb, 0
        je ok
        xor eax, eax
    ok:
        sub esp, 8
        push esi
        mov esi, eax
        jmp dword ptr [g_qfmpoint_ret]
    }
}
/* host: StateManual "search body" (call qfmLock at +0x73E07, si = body) */
static int __cdecl sm_open_c(int si) { return qfm_blocked((short)si); }
static __declspec(naked) void sm_open_stub(void)
{
    __asm {
        pushad
        push esi
        call sm_open_c
        add esp, 4
        mov g_qb2, eax
        popad
        cmp g_qb2, 0
        jne blocked
        jmp dword ptr [g_qfmlock_fn]
    blocked:
        add esp, 4
        jmp dword ptr [g_sm_done]
    }
}
static void guest_hold_tick(void)
{
    static DWORD last; static int lastp, lastt; struct ext_hold m; DWORD now = GetTickCount(); int p = held_body(), tr = (g_tr_open || g_tr_pending) ? g_tr_trader : 0;
    if (p > 0 && (!g_cl_ent || !g_cl_ent[p] || (V.sv_ent[p] && V.sv_ent[p] != g_cl_ent[p]))) p = 0;   /* our own things are ours */
    if (p == lastp && tr == lastt && now - last < 1000) return;
    if (now - last < 150) return;
    last = now; lastp = p; lastt = tr;
    memset(&m, 0, sizeof m); m.h.magic = SYNC_MAGIC; m.h.kind = K_HOLD; m.h.seq = now; m.pid = p; m.trade = tr;
    sync_send(0, &m, sizeof m);
}
static void host_hold_rx(BYTE *b, int n)
{
    struct ext_hold *m = (struct ext_hold *)b; static int last, logs;
    if (n < (int)sizeof *m) return;
    g_guest_hold = m->pid; g_guest_hold_t = GetTickCount(); g_guest_trade = m->trade;
    if (m->pid != last && logs < 40) { logs++; logf("host: guest %s body %d", m->pid ? "has opened" : "closed", m->pid ? m->pid : last); }
    last = m->pid;
}
static int pos_skip_type(DWORD t)
{
    return t == 0x706C6179 || t == 'body' || t == 'bird' || t == 'fish' || t == 'bfly' || t == 'parr' || !dedupe_type(t);
}
static void host_apos_tick(void)
{
    static DWORD last; static struct ext_apos m; DWORD now = GetTickCount(); float gp[8][3]; int ng = 0, p, k;
    if (!g_pos_on || now - last < 1000) return;
    last = now;
    for (p = 1; p < 4096 && ng < 8; p++) if (is_guest_player((BYTE *)V.sv_ent[p])) abs_pos((BYTE *)V.sv_ent[p], gp[ng++]);
    if (!ng) return;
    memset(&m, 0, sizeof m); m.h.magic = SYNC_MAGIC; m.h.kind = K_APOS; m.h.seq = now;
    for (p = 1; p <= 0xC00 && m.n < APOS_MAX; p++) {
        BYTE *e = (BYTE *)V.sv_ent[p]; float a[3]; int near_ = 0;
        if (!e || IsBadReadPtr(e, 0x940) || pos_skip_type(*(DWORD *)(e + 8)) || *(int *)(e + 0x938) == 0xA) continue;
        abs_pos(e, a);
        for (k = 0; k < ng; k++) { float dx = a[0] - gp[k][0], dz = a[2] - gp[k][2]; if (dx * dx + dz * dz < 15000.0f * 15000.0f) near_ = 1; }
        if (!near_) continue;
        m.e[m.n].pid = (short)p; m.e[m.n].p[0] = a[0]; m.e[m.n].p[1] = a[1]; m.e[m.n].p[2] = a[2]; m.n++;
    }
    sync_send(1, &m, (int)((BYTE *)&m.e[m.n] - (BYTE *)&m));
}
static void guest_apos_rx(BYTE *b, int n)
{
    struct ext_apos *m = (struct ext_apos *)b; int i, moved = 0, missing = 0, worst = 0; float wd = 0; char nm[5];
    static int logs, sums; static DWORD last_sum; static int tot_moved, tot_missing;
    if (!g_pos_on || n < (int)((BYTE *)&m->e - b) || m->n < 0 || m->n > APOS_MAX || n < (int)((BYTE *)&m->e[m->n] - b) || !g_cl_ent) return;
    for (i = 0; i < m->n; i++) {
        int p = m->e[i].pid; BYTE *c; float a[3], d[3], dd;
        if (p <= 0 || p >= 4096) continue;
        c = (BYTE *)g_cl_ent[p];
        if (!c || IsBadReadPtr(c, 0x940)) { missing++; continue; }
        if (V.sv_ent[p] && V.sv_ent[p] != (void *)c) continue;
        abs_pos(c, a);
        d[0] = m->e[i].p[0] - a[0]; d[1] = m->e[i].p[1] - a[1]; d[2] = m->e[i].p[2] - a[2];
        dd = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
        if (dd > 300.0f * 300.0f && dd < 1e12f) {
            move_ent(c, d); moved++;
            if (dd > wd) { wd = dd; worst = p; }
            if (logs < 40) { logs++; tname(*(DWORD *)(c + 8), nm); logf("npcs: host NPC %d (%s) was %.0f units away from where the host has it - moved here", p, nm, (float)sqrt(dd)); }
        }
    }
    tot_moved += moved; tot_missing += missing;
    if (GetTickCount() - last_sum > 30000 && sums < 40) {
        last_sum = GetTickCount(); sums++;
        logf("npcs: last 30 s: %d host NPC positions fixed here, %d host NPCs near us missing here (this packet %d NPCs)", tot_moved, tot_missing, m->n);
        tot_moved = tot_missing = 0;
    }
    (void)worst;
}

/* 0.16.9 b) The guest did not see the host's traffic driving around (the host's cars saw the guest and
 * stopped for it). Every second the host sends where its vehicles near a guest are and which way they face
 * (+0x2C..+0x34, the car's yaw is +0x30); a guest copy more than 5 m off is moved and turned there, and the
 * guest logs host vehicles it has no copy of at all. */
#define K_VPOS 18
#define VPOS_MAX 40
#pragma pack(push, 1)
struct ext_vpos { struct ext_hdr h; int n; struct { short pid; DWORD type; float p[3], a[3]; } e[VPOS_MAX]; };
#pragma pack(pop)
static int is_vehicle_type(DWORD t)
{
    static const DWORD v[] = { 'ecar','ehel','epln','eshp','etnk','ntnk','taxi' }; int i;   /* 0.16.18: 'ecrt' is a creature */
    for (i = 0; i < (int)(sizeof v / sizeof *v); i++) if (t == v[i]) return 1;
    if (!g_ischild_tried) { g_ischild_tried = 1; g_ischild = (fn_ischild)GetProcAddress(GetModuleHandleA("vital.dll"), "?pwIsTypeChildOf@@YAHHH@Z"); }
    return g_ischild && (g_ischild((int)t, 'ecar') || g_ischild((int)t, 'ehel') || g_ischild((int)t, 'eshp'));
}
static void host_vpos_tick(void)
{
    static DWORD last; static struct ext_vpos m; DWORD now = GetTickCount(); float gp[8][3]; int ng = 0, p, k;
    if (!g_pos_on || now - last < 1000) return;
    last = now;
    for (p = 1; p < 4096 && ng < 8; p++) if (is_guest_player((BYTE *)V.sv_ent[p])) abs_pos((BYTE *)V.sv_ent[p], gp[ng++]);
    if (!ng) return;
    memset(&m, 0, sizeof m); m.h.magic = SYNC_MAGIC; m.h.kind = K_VPOS; m.h.seq = now;
    for (p = 1; p <= 0xC00 && m.n < VPOS_MAX; p++) {
        BYTE *e = (BYTE *)V.sv_ent[p]; float a[3]; int near_ = 0; DWORD t;
        if (!e || IsBadReadPtr(e, 0x940)) continue;
        t = *(DWORD *)(e + 8);
        if (!is_vehicle_type(t)) continue;
        abs_pos(e, a);
        for (k = 0; k < ng; k++) { float dx = a[0] - gp[k][0], dz = a[2] - gp[k][2]; if (dx * dx + dz * dz < 20000.0f * 20000.0f) near_ = 1; }
        if (!near_) continue;
        m.e[m.n].pid = (short)p; m.e[m.n].type = t;
        for (k = 0; k < 3; k++) { m.e[m.n].p[k] = a[k]; m.e[m.n].a[k] = ((float *)(e + 0x2C))[k]; }
        m.n++;
    }
    sync_send(1, &m, (int)((BYTE *)&m.e[m.n] - (BYTE *)&m));
}
static void guest_vpos_rx(BYTE *b, int n)
{
    struct ext_vpos *m = (struct ext_vpos *)b; int i, k, moved = 0, missing = 0; char nm[5];
    static int logs, mlogs, sums; static DWORD last_sum; static int tot_moved, tot_missing, seen_missing[64], nseen;
    if (!g_pos_on || n < (int)((BYTE *)&m->e - b) || m->n < 0 || m->n > VPOS_MAX || n < (int)((BYTE *)&m->e[m->n] - b) || !g_cl_ent) return;
    for (i = 0; i < m->n; i++) {
        int p = m->e[i].pid; BYTE *c; float a[3], d[3], dd;
        if (p <= 0 || p >= 4096) continue;
        c = (BYTE *)g_cl_ent[p];
        if (!c || IsBadWritePtr(c, 0x940) || *(DWORD *)(c + 8) != m->e[i].type) {
            missing++;
            if (mlogs < 30) { int j; for (j = 0; j < nseen; j++) if (seen_missing[j] == p) break;
                if (j == nseen) { if (nseen < 64) seen_missing[nseen++] = p; mlogs++; tname(m->e[i].type, nm);
                    logf("cars: host vehicle %d (%s) has no copy here%s", p, nm, c ? " (that number is something else here)" : ""); } }
            continue;
        }
        if (V.sv_ent[p] && V.sv_ent[p] != (void *)c) continue;
        abs_pos(c, a);
        d[0] = m->e[i].p[0] - a[0]; d[1] = m->e[i].p[1] - a[1]; d[2] = m->e[i].p[2] - a[2];
        dd = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
        if (dd > 500.0f * 500.0f && dd < 1e12f) {
            move_ent(c, d); moved++;
            for (k = 0; k < 3; k++) if (m->e[i].a[k] > -20.0f && m->e[i].a[k] < 20.0f) ((float *)(c + 0x2C))[k] = m->e[i].a[k];
            if (logs < 40) { logs++; tname(m->e[i].type, nm); logf("cars: host vehicle %d (%s) was %.0f units away from where the host has it - moved here", p, nm, (float)sqrt(dd)); }
        }
    }
    tot_moved += moved; tot_missing += missing;
    if (GetTickCount() - last_sum > 30000 && sums < 40) {
        last_sum = GetTickCount(); sums++;
        logf("cars: last 30 s: %d host vehicle positions fixed here, %d host vehicles near us missing here (this packet %d vehicles)", tot_moved, tot_missing, m->n);
        tot_moved = tot_missing = 0;
    }
}
static void host_sleep_rx(BYTE *b, int n)
{
    struct ext_sleep *m = (struct ext_sleep *)b; BYTE *g = (BYTE *)GetModuleHandleA("game.dll");
    if (n < (int)sizeof *m || !g || !(m->secs > 0 && m->secs < 3 * 86400.0f)) return;
    if (!g_sleep_share) { logf("host: guest slept %.0f game seconds (guest_sleep_moves_time=0, clock not moved)", m->secs); return; }
    *(float *)(g + GT_START) += m->secs;
    logf("host: guest slept %.0f game seconds - shared clock moved forward", m->secs);
}
static void guest_trade_tick(void);
static void guest_tmoney_tick(void);
static void guest_car_tick(void);
static void guest_pause_tick(void);
static void guest_misc_tick(void)
{
    static int slogs; DWORD now = GetTickCount();
    if (g_sleep_fn && g_sleep_t && *g_sleep_t != 0.0f) {
        float secs = g_sleep_secs ? *g_sleep_secs : 0;
        g_sleep_fn();
        if (*g_sleep_t == 0.0f) {
            struct ext_sleep m;
            if (slogs++ < 20) logf("guest: sleep finished (%.0f game seconds), screen faded back in", secs);
            memset(&m, 0, sizeof m); m.h.magic = SYNC_MAGIC; m.h.kind = K_SLEEP; m.h.seq = now; m.secs = secs;
            sync_send(0, &m, sizeof m);
        }
    }
    if (g_fade_black && o_gmsgout && now - g_fade_t > 20000 && !(g_dlg_active && *g_dlg_active) && !(g_sleep_t && *g_sleep_t != 0.0f)) {
        static int logs;
        g_fade_black = 0;
        o_gmsgout(3, 0x806B, (void *)1, (void *)2);
        if (logs++ < 20) logf("guest: screen was black for 20 s with nothing to bring it back - faded back in");
    }
    guest_trade_tick();
    guest_tmoney_tick();
    guest_car_tick();
    guest_drive_tick();
    guest_pause_tick();
    guest_hold_tick();
}

/* 0.16.8 guest: never lock the host's bodies through the game's own network code. The guest's qfmPoint /
 * qfmLock call stInventoryLock, which sends a lock to the host: the host then locked the body for machine 2
 * (0.16.7 log "locked by machine 2"), stopped its updates to the guest while it was locked, and the guest's
 * unlock later wrote the guest's copy back over the host's - items one player put in (the AKM) never reached
 * the other. Our side channel carries all body changes, so the guest's game skips lock/unlock of host objects. */
typedef void (__cdecl *fn_invlock)(short pid);
static fn_invlock o_invlock, o_invunlock; static int g_lock_skips;
static int host_obj_here(short pid)
{
    return *V.mode == 4 && pid > 0 && pid < 4096 && g_cl_ent && g_cl_ent[pid] && (!V.sv_ent[pid] || V.sv_ent[pid] == g_cl_ent[pid]);
}
static void __cdecl my_invlock(short pid)
{
    if (host_obj_here(pid)) { if (g_lock_skips++ < 10) logf("guest: not locking the host's body %d through the game (our side channel syncs it)", pid); return; }
    o_invlock(pid);
}
static void __cdecl my_invunlock(short pid)
{
    if (host_obj_here(pid)) return;
    o_invunlock(pid);
}
static void hook_guest_locks(BYTE *g)
{
    void **a = find_iat((HMODULE)g, "vital.dll", "?stInventoryLock@@YAXF@Z"), **b = find_iat((HMODULE)g, "vital.dll", "?stInventoryUnlock@@YAXF@Z");
    if (a && b) { o_invlock = (fn_invlock)patch_iat(a, (void *)my_invlock); o_invunlock = (fn_invlock)patch_iat(b, (void *)my_invunlock); }
    logf("0.16.8: guest skips the game's own locks of host bodies: %s", a && b ? "on" : "NOT installed (import not found)");
}
static void install_0166(BYTE *g, int host)
{
    int ok_q = 0, ok_p = 0, ok_o = 0, ok_s = 0, ok_l = 0; DWORD old;
    g_pos_on = GetPrivateProfileIntA("coop", "fix_npc_positions", 1, g_ini);
    g_sleep_share = GetPrivateProfileIntA("coop", "guest_sleep_moves_time", 1, g_ini);
    if (*(DWORD *)(g + 0xC00AA) == (DWORD)(g + 0x7F5828) && *(DWORD *)(g + 0xC00B1) == (DWORD)(g + 0x7F582C)) {
        g_q5828 = (short *)(g + 0x7F5828); g_q582c = (short *)(g + 0x7F582C); ok_q = 1;
    }
    if (ok_q && GetPrivateProfileIntA("coop", "one_looter_per_body", 1, g_ini)) {
        BYTE *f = g + 0xBFCA0;
        if (f[0] == 0x83 && f[1] == 0xEC && f[2] == 0x08 && f[3] == 0x56 && f[4] == 0x8B && f[5] == 0xF0) {
            g_qfmpoint_ret = f + 6;
            VirtualProtect(f, 6, PAGE_EXECUTE_READWRITE, &old);
            f[0] = 0xE9; *(DWORD *)(f + 1) = (DWORD)((BYTE *)qfmpoint_stub - (f + 5)); f[5] = 0x90;
            VirtualProtect(f, 6, old, &old); FlushInstructionCache(GetCurrentProcess(), f, 6);
            ok_p = 1;
        }
        if (host) {
            BYTE *c = g + 0x73E07;
            if (c[0] == 0xE8 && c + 5 + *(int *)(c + 1) == g + 0xC00A0) {
                g_qfmlock_fn = g + 0xC00A0; g_sm_done = g + 0x74075;
                VirtualProtect(c, 5, PAGE_EXECUTE_READWRITE, &old);
                *(int *)(c + 1) = (int)((BYTE *)sm_open_stub - (c + 5));
                VirtualProtect(c, 5, old, &old); FlushInstructionCache(GetCurrentProcess(), c, 5);
                ok_o = 1;
            }
        }
    }
    {   BYTE *f = (BYTE *)g_invadd;
        if (f && f[0x36] == 0xB9 && f[0x4B] == 0xE9) {
            g_invq = *(BYTE ***)(f + 0x37); g_invnewcmd = (fn_v15)(f + 0x50 + *(int *)(f + 0x4C)); ok_l = 1;
        }
        g_lockmid = (fn_lockmid)GetProcAddress(GetModuleHandleA("vital.dll"), "?stInventoryGetLockMID@@YAHF@Z");
        g_invfetch = (fn_invfetch)GetProcAddress(GetModuleHandleA("vital.dll"), "?stInventoryFetch@@YAHF@Z");
        if (g_lockmid) { BYTE *lm = (BYTE *)g_lockmid;
            if (lm[0x12] == 0x69 && *(DWORD *)(lm + 0x14) == 0x64C && lm[0x18] == 0x0F && lm[0x19] == 0xBF && lm[0x1A] == 0x80) g_lockmid_tab = *(BYTE **)(lm + 0x1B); }
    }
    if (!host) {
        BYTE *sl = g + 0xC6D60;
        if (sl[0] == 0xD9 && sl[6] == 0xD9 && *(DWORD *)(sl + 8) == (DWORD)(g + 0x7F5880)) {
            g_sleep_fn = (fn_v15)sl; g_sleep_t = (float *)(g + 0x7F5880); g_sleep_secs = (float *)(g + 0x7F5884); ok_s = 1;
        }
        hook_game_msgout(g);
        if (GetPrivateProfileIntA("coop", "guest_skip_game_locks", 1, g_ini)) hook_guest_locks(g);
    }
    logf("0.16.6: one looter per body %d/%d%s, inventory queue %d (%p), sleep %d, npc position fix %d, guest sleep moves clock %d",
         ok_q, ok_p, host ? (ok_o ? " + search screen" : " (search screen NOT guarded)") : "", ok_l, (void *)g_invq, ok_s, g_pos_on, g_sleep_share);
    logf("0.16.7: host waits while a body is still locked (lock owner %p, table %p)", (void *)g_lockmid, (void *)g_lockmid_tab);
}

/* ==== 0.16.9 =============================================================================================
 * a) Shops on the guest sold nothing. dlgQAFinished ("trade", call +0xA9764) runs tradeStart(eax trader,
 *    ecx npc pid): the window inventory (npc pid) is a copy of the vendor's STOCK, an inventory kept under
 *    pid trader+0x1000. Stock is filled by tradeUpdateInventory / the save - only on the host. Now the
 *    guest asks the host for the stock first (K_INVREQ on that pid) and opens the window when it arrives;
 *    tradeStop (call +0x15AAB, window -> stock) sends what changed back as a numbered change (K_INVDELTA,
 *    host takes only what is still there, the guest gives back what it could not have). One trader per
 *    vendor at a time (host's vendor in the K_DEAD packet, the guest's in K_HOLD).
 * b) "PAUSED" then the game quit: a dialog action fades out and pauses (stSetPause(6,0), DlgFadeDelayTime =
 *    now + 3 s); gameNewFrame fades back in and unpauses, but not on a paused guest. The guest does it.
 * c) Crash in vital sndFetch from t_car::clRcvMsg: the host's car carries sound numbers of the HOST's game;
 *    game.dll's sndFetch calls are guarded and give "no sound" for a bad number. */
typedef double (__cdecl *fn_dtime)(void);
typedef BYTE (__cdecl *fn_getpause)(void);
typedef void (__cdecl *fn_qlist)(int);
typedef void *(__cdecl *fn_sndfetch)(DWORD);
static BYTE *g_tradestart_fn, *g_tradestop_fn; static int g_trade_on, g_tq, g_am_host = -1;   /* 0.16.11: fixed role, not *V.mode */
static int g_tr_npc, g_tr_nbase;
static DWORD g_tr_t, g_tr_pend_seq, g_tr_pend_t; static int g_tr_pend_len, g_tr_tries, g_tr_busy;
static short g_tr_base[INV_MAX][2]; static struct ext_inv g_tr_pend;
static float *g_dlgfade; static fn_dtime g_curtimeraw; static fn_getpause g_getpause; static fn_qlist g_dlgrefresh;
static fn_sndfetch o_sndfetch; static int g_snd_bad;

static int host_trading(void) { return g_game_base ? *(int *)(g_game_base + 0x7F58A8) : 0; }

static void trade_call_start(int trader, int npc)
{
    BYTE *f = g_tradestart_fn;
    __asm {
        mov eax, trader
        mov ecx, npc
        call f
    }
}
static void guest_trade_open(int from_host)
{
    int s = g_tr_trader + 0x1000;
    g_tr_pending = 0;
    if (!from_host) logf("guest: the host did not send vendor %d's stock in time - opening the shop with what we have", g_tr_trader);
    trade_call_start(g_tr_trader, g_tr_npc);
    g_tr_open = host_trading() == g_tr_trader;          /* tradeStart refuses if a trade is already running */
    g_tr_nbase = inv_read(s, g_tr_base, INV_MAX);
    g_tr_money0 = (g_tr_npc > 0 && g_tr_npc < 4096 && npc_money_ok((BYTE *)g_cl_ent[g_tr_npc])) ? *(int *)((BYTE *)g_cl_ent[g_tr_npc] + 0x1014C) : 0;
    logf("guest: shop of vendor %d (NPC %d) opened, %d kinds of goods%s", g_tr_trader, g_tr_npc, g_tr_nbase, g_tr_open ? "" : " - the game did not open it");
}
/* the dialog's "trade": 1 = handled here (do not run the game's tradeStart now) */
static int __cdecl trade_start_c(int trader, int npc)
{
    struct ext_inv q; DWORD now = GetTickCount();
    static int logs;
    /* 0.16.11: the guest runs dialogs with stMode set to 1 for the call (interact_tick), and the dialog's
     * "trade" lands here inside that call - 0.16.9 looked at *V.mode, saw 1 and let the game open the
     * guest's own empty shop. Decide by this machine's role instead. */
    if (logs++ < 30) logf("%s: dialog trade with vendor %d (NPC %d), stMode %d now", g_am_host == 1 ? "host" : "guest", trader, npc, *V.mode);
    if (!g_trade_on || trader <= 0 || trader >= 0x2000 || g_am_host < 0) return 0;
    if (g_am_host) {
        if (g_guest_trade == trader) { aprint("The other player is trading with this person."); logf("host: vendor %d is trading with the guest - not opened here", trader); return 1; }
        return 0;
    }
    if (g_host_trade == trader) { aprint("The other player is trading with this person."); logf("guest: vendor %d is trading with the host - not opened here", trader); return 1; }
    g_tr_pending = 1; g_tr_trader = trader; g_tr_npc = npc; g_tr_t = now;
    memset(&q, 0, sizeof q); q.h.magic = SYNC_MAGIC; q.h.kind = K_INVREQ; q.h.seq = now; q.pid = trader + 0x1000; q.n = npc;
    sync_send(0, &q, (int)((BYTE *)&q.it - (BYTE *)&q));
    logf("guest: asked the host for vendor %d's goods (NPC %d)", trader, npc);
    return 1;
}
static __declspec(naked) void trade_start_stub(void)
{
    __asm {
        pushad
        push ecx
        push eax
        call trade_start_c
        add esp, 8
        mov g_tq, eax
        popad
        cmp g_tq, 0
        jne skip
        jmp dword ptr [g_tradestart_fn]
    skip:
        ret
    }
}
/* guest: K_INVDATA for the stock we are waiting for */
static int guest_trade_rx(struct ext_inv *m)
{
    int s = g_tr_trader + 0x1000, k;
    if (!g_tr_pending || m->pid != s) return 0;
    if (g_invdel) g_invdel((short)s);
    if (g_invcreate) g_invcreate((short)s, m->maxw > 0 ? m->maxw : 1000.0f);
    for (k = 0; k < m->n; k++) if (m->it[k][0] > 0 && m->it[k][1] > 0) g_invraw((short)s, m->it[k][0], (unsigned short)m->it[k][1], 0);
    g_tr_t = GetTickCount() - 100000;                   /* opened from the tick once the adds are done */
    return 1;
}
/* 0x8014 (inventory window closed) -> tradeStop: window -> stock. Guest: send what changed to the host. */
static void __cdecl my_tradestop(void)
{
    int trader = host_trading(), s, nc, k, nd = 0; short cur[INV_MAX][2]; static int logs;
    ((fn_v15)g_tradestop_fn)();
    if (g_am_host != 0 || !g_tr_open || trader != g_tr_trader) { g_tr_open = 0; return; }
    g_tr_open = 0; s = trader + 0x1000;
    if (g_tr_npc > 0 && g_tr_npc < 4096 && npc_money_ok((BYTE *)g_cl_ent[g_tr_npc])) {   /* 0.16.10: vendor cash */
        int now_m = *(int *)((BYTE *)g_cl_ent[g_tr_npc] + 0x1014C);
        if (now_m != g_tr_money0) {
            memset(&g_tm, 0, sizeof g_tm); g_tm.h.magic = SYNC_MAGIC; g_tm.h.kind = K_TMONEY; if (!g_dseq) g_dseq = GetTickCount(); g_tm.h.seq = ++g_dseq;
            g_tm.npc = g_tr_npc; g_tm.money = now_m; g_tm.delta = now_m - g_tr_money0;
            sync_send(0, &g_tm, sizeof g_tm); g_tm_pend = 1; g_tm_tries = 1; g_tm_t = GetTickCount();
            logf("guest: vendor NPC %d money changed by %+d in the shop - sent to the host", g_tr_npc, g_tm.delta);
        }
    }
    nc = inv_read(s, cur, INV_MAX);
    if (inv_same(cur, nc, g_tr_base, g_tr_nbase)) { logf("guest: left vendor %d's shop, nothing traded", trader); return; }
    memset(&g_tr_pend, 0, sizeof g_tr_pend); g_tr_pend.h.magic = SYNC_MAGIC; g_tr_pend.h.kind = K_INVDELTA; g_tr_pend.pid = s;
    if (!g_dseq) g_dseq = GetTickCount();
    g_tr_pend.h.seq = ++g_dseq;
    for (k = 0; k < g_tr_nbase && nd < INV_MAX; k++) {
        int d = inv_count_of(cur, nc, g_tr_base[k][0]) - g_tr_base[k][1];
        if (d) { g_tr_pend.it[nd][0] = g_tr_base[k][0]; g_tr_pend.it[nd][1] = (short)d; nd++; }
    }
    for (k = 0; k < nc && nd < INV_MAX; k++)
        if (!inv_count_of(g_tr_base, g_tr_nbase, cur[k][0])) { g_tr_pend.it[nd][0] = cur[k][0]; g_tr_pend.it[nd][1] = cur[k][1]; nd++; }
    g_tr_pend.n = nd; g_tr_pend_len = (int)((BYTE *)&g_tr_pend.it[nd] - (BYTE *)&g_tr_pend);
    g_tr_pend_seq = g_tr_pend.h.seq; g_tr_pend_t = GetTickCount(); g_tr_tries = 1; g_tr_busy = 0;
    sync_send(0, &g_tr_pend, g_tr_pend_len);
    if (logs++ < 40) logf("guest: left vendor %d's shop, %d kinds of goods changed - sent to the host (change #%lu)", trader, nd, g_tr_pend_seq);
}
/* guest: answer to our shop change; 1 = it was ours */
static int guest_trade_ack(struct ext_inv *m, int n)
{
    BYTE *me; int mp, k, back = 0;
    if (!g_tr_pend_seq || m->h.seq != g_tr_pend_seq) return 0;
    if (m->n != -1 && (m->n < 0 || m->n > INV_MAX || n < (int)((BYTE *)&m->it[m->n] - (BYTE *)m))) return 1;
    if (m->n == -1) { if (!g_tr_busy) logf("guest: the host is using vendor %d's shop, our change waits", m->pid - 0x1000); g_tr_busy = 1; g_tr_tries = 0; return 1; }
    g_tr_pend_seq = 0;
    me = local_player(); mp = me ? *(short *)(me + 0x14) : 0;
    for (k = 0; k < m->n && k < INV_MAX && mp > 0 && g_invrem; k++) {
        int have = g_invcount ? g_invcount((short)mp, m->it[k][0]) : m->it[k][1], r = m->it[k][1] < have ? m->it[k][1] : have;
        if (r > 0) { g_invrem((short)mp, m->it[k][0], (unsigned short)r, 0); back += r; }
    }
    logf("guest: the host took our shop change for vendor %d%s", m->pid - 0x1000, back ? " - some goods were already sold there, given back" : "");
    return 1;
}
static void guest_trade_tick(void)
{
    DWORD now = GetTickCount();
    if (g_tr_pending && (!g_invq || !inv_pending(g_tr_trader + 0x1000)) && now - g_tr_t > 3000) guest_trade_open(now - g_tr_t > 50000);
    if (g_tr_pend_seq && now - g_tr_pend_t > 700) {
        if (g_tr_tries++ < 15) { g_tr_pend_t = now; sync_send(0, &g_tr_pend, g_tr_pend_len); }
        else { logf("guest: the host never answered shop change #%lu", g_tr_pend_seq); g_tr_pend_seq = 0; }
    }
}
/* guest: dialog fade-out + pause that nothing brings back */
static void guest_pause_tick(void)
{
    static DWORD stuck_since; static int logs; BYTE p; DWORD now = GetTickCount();
    if (!g_getpause || !g_stpause) return;
    p = g_getpause();
    if ((p & 0x0C) != 4) { stuck_since = 0; return; }
    if (g_dlgfade && *g_dlgfade != 0.0f && g_curtimeraw && g_curtimeraw() > (double)*g_dlgfade + 1.0) {
        if (o_gmsgout) o_gmsgout(3, 0x806B, (void *)1, (void *)2);
        g_stpause(0, 0);
        if (g_dlgrefresh) g_dlgrefresh(0);
        *g_dlgfade = 0.0f;
        if (logs++ < 30) logf("guest: dialog pause was not lifted by the game - faded back in and unpaused");
        stuck_since = 0;
        return;
    }
    if (g_dlgfade && *g_dlgfade == 0.0f && !(g_dlg_active && *g_dlg_active) && !g_tr_open && !g_tr_pending) {
        if (!stuck_since) stuck_since = now;
        else if (now - stuck_since > 8000) {
            g_stpause(0, 0); stuck_since = 0;
            if (logs++ < 30) logf("guest: game stayed paused (%02X) for 8 s with no dialog or shop - unpaused", p);
        }
    } else stuck_since = 0;
}
static void *__cdecl my_sndfetch(DWORD h)
{
    __try { return o_sndfetch(h); }
    __except (1) { if (g_snd_bad++ < 10) logf("sound: bad sound number %lu (another machine's) - ignored", h); return NULL; }
}
static void install_0169(BYTE *g, int host)
{
    BYTE *c = g + 0xA9764, *t = g + 0x15AAB; DWORD old; int ok_s = 0, ok_t = 0, ok_p = 0; void **sf;
    HMODULE v = GetModuleHandleA("vital.dll");
    g_trade_on = GetPrivateProfileIntA("coop", "sync_shops", 1, g_ini);
    g_am_host = host ? 1 : 0;
    if (g_trade_on && c[0] == 0xE8 && c + 5 + *(int *)(c + 1) == g + 0xC9290 && g[0xC9290] == 0x56) {
        g_tradestart_fn = g + 0xC9290;
        VirtualProtect(c, 5, PAGE_EXECUTE_READWRITE, &old); *(int *)(c + 1) = (int)((BYTE *)trade_start_stub - (c + 5)); VirtualProtect(c, 5, old, &old);
        FlushInstructionCache(GetCurrentProcess(), c, 5);
        ok_s = 1;
        if (!host && t[0] == 0xE8 && t + 5 + *(int *)(t + 1) == g + 0xC9320) {
            g_tradestop_fn = g + 0xC9320;
            VirtualProtect(t, 5, PAGE_EXECUTE_READWRITE, &old); *(int *)(t + 1) = (int)((BYTE *)my_tradestop - (t + 5)); VirtualProtect(t, 5, old, &old);
            FlushInstructionCache(GetCurrentProcess(), t, 5);
            ok_t = 1;
        }
    }
    if (!host) {
        g_curtimeraw = (fn_dtime)GetProcAddress(v, "?GetCurTimeRaw@@YANXZ");
        g_getpause = (fn_getpause)GetProcAddress(v, "?stGetPause@@YAEXZ");
        if (g[0x13100] == 0xD9 && g[0x13101] == 0x05 && g[0x1314F] == 0xE8 && *(DWORD *)(g + 0x13115) == *(DWORD *)(g + 0x13102)) {
            g_dlgfade = *(float **)(g + 0x13102);
            g_dlgrefresh = (fn_qlist)(g + 0x13154 + *(int *)(g + 0x13150));
            ok_p = 1;
        }
    }
    if (host && GetPrivateProfileIntA("coop", "host_restock_vendors", 1, g_ini) && g[0xCA080] == 0xA1 && *(DWORD *)(g + 0xCA081) == (DWORD)(g + 0x7F58A8))
        g_restock_fn = (fn_v15)(g + 0xCA080);
    sf = find_iat((HMODULE)g, "vital.dll", "?sndFetch@@YAPAUsndTrack@@K@Z");
    if (sf) o_sndfetch = (fn_sndfetch)patch_iat(sf, (void *)my_sndfetch);
    logf("0.16.9: shops synced %d%s, dialog pause fix %d, sound guard %d", ok_s, host ? "" : (ok_t ? " (+ shop close)" : " (shop close NOT hooked)"), ok_p, sf != NULL);
    logf("0.16.10: vendor money synced, host restocks vendors %s", host ? (g_restock_fn ? "on" : "OFF") : "(host only)");
}

/* 0.16.10: vendor money and restocking (K_TMONEY / ext_tmoney / npc_money_ok are declared further up).
 * - A vendor's cash is on the vendor NPC (+0x1014C, set by t_npc::AdjustNewParams from tradeGetMoney when it
 *   spawns). The guest's copy of a host vendor never gets it, so it could not pay. The host now sends the
 *   vendor's cash with the stock (K_TMONEY 19); when the guest leaves the shop, the change goes back.
 * - Restocking (tradeUpdateInventory +0xCA080, once per game day for every vendor) sits in the gameNewFrame
 *   block that only runs in stMode 1/2, so nobody restocked in co-op. The host runs it now. */
/* host: the guest asked for a vendor's stock; n of the request = the vendor NPC */
static void host_send_tmoney(int npc)
{
    BYTE *e; struct ext_tmoney m;
    if (npc <= 0 || npc >= 4096 || !npc_money_ok(e = (BYTE *)V.sv_ent[npc])) return;
    memset(&m, 0, sizeof m); m.h.magic = SYNC_MAGIC; m.h.kind = K_TMONEY; m.h.seq = GetTickCount(); m.npc = npc; m.money = *(int *)(e + 0x1014C);
    sync_send(1, &m, sizeof m);
}
static void tmoney_rx(int host, BYTE *b, int n)
{
    struct ext_tmoney *m = (struct ext_tmoney *)b; BYTE *e; static DWORD last_seq; static int logs;
    if (n < (int)sizeof *m || m->npc <= 0 || m->npc >= 4096) return;
    if (!host) {
        e = (BYTE *)g_cl_ent[m->npc];
        if (m->delta == 0 && npc_money_ok(e)) {
            *(int *)(e + 0x1014C) = m->money;
            if (logs++ < 30) logf("guest: vendor NPC %d has %d money (from the host)", m->npc, m->money);
        }
        return;
    }
    if (m->h.seq == last_seq) return;                    /* a resend */
    last_seq = m->h.seq;
    e = (BYTE *)V.sv_ent[m->npc];
    if (!npc_money_ok(e)) return;
    *(int *)(e + 0x1014C) += m->delta;
    if (logs++ < 30) logf("host: guest traded with vendor NPC %d - its money %+d, now %d", m->npc, m->delta, *(int *)(e + 0x1014C));
}
static void guest_tmoney_tick(void)
{
    if (g_tm_pend && GetTickCount() - g_tm_t > 400) {
        g_tm_t = GetTickCount();
        sync_send(0, &g_tm, sizeof g_tm);
        if (++g_tm_tries >= 4) g_tm_pend = 0;              /* the host ignores repeats */
    }
}
static void host_restock_tick(void)
{
    static DWORD last; static int logs; BYTE *g = g_game_base; int day0;
    if (!g_restock_fn || !g || GetTickCount() - last < 1000) return;
    last = GetTickCount();
    day0 = *(int *)(g + 0x116D64);
    g_restock_fn();
    if (*(int *)(g + 0x116D64) != day0 && logs++ < 20) logf("host: new game day - vendors restocked");
}

/* 0.16.12 (1): money the guest pays a vendor.
 * gameChangeAmountOfMoney(pidA, amtA, pidB, amtB) (game +0x10B90, called from Xenus.exe's shop screen through
 * its import) returns at once unless sv_ent[] has BOTH objects. The guest's vendor is the host's copy (cl_ent
 * only), so the guest kept its money and the vendor got none. For that call the copy is put into sv_ent. */
typedef void (__cdecl *fn_chmoney)(int, float, int, float);
static fn_chmoney o_chmoney;
static void __cdecl my_chmoney(int a, float fa, int b, float fb)
{
    void *pa = NULL, *pb = NULL; static int logs;
    if (!g_am_host && g_cl_ent) {
        if (a > 0 && a < 4096 && !V.sv_ent[a] && g_cl_ent[a] && !IsBadReadPtr((void *)g_cl_ent[a], 0x940)) V.sv_ent[a] = pa = (void *)g_cl_ent[a];
        if (b > 0 && b < 4096 && b != a && !V.sv_ent[b] && g_cl_ent[b] && !IsBadReadPtr((void *)g_cl_ent[b], 0x940)) V.sv_ent[b] = pb = (void *)g_cl_ent[b];
    }
    o_chmoney(a, fa, b, fb);
    if (pa && V.sv_ent[a] == pa) V.sv_ent[a] = NULL;
    if (pb && V.sv_ent[b] == pb) V.sv_ent[b] = NULL;
    if (logs++ < 40) logf("%s: money %d %+.0f, %d %+.0f%s", g_am_host ? "host" : "guest", a, fa, b, fb, (pa || pb) ? " (host's copy used for the vendor)" : "");
}

/* 0.16.12 (2): items. "give SID [COUNT]" adds an item to your inventory, "finditem TEXT" looks up SIDs by name,
 * "hostitems" asks the host for its own inventory and lists what you do not have (quest items the guest
 * never got, e.g. given in a dialog that only ran on the host). K_PINV 20: guest -> host (n = 0) asks,
 * host -> guest answers with its player's items. */
#define K_PINV 20
#define PINV_MAX 200
#pragma pack(push, 1)
struct ext_pinv { struct ext_hdr h; int n; short it[PINV_MAX][2]; };
#pragma pack(pop)
typedef void (__cdecl *fn_sidname)(int, char *);
static fn_sidname g_sidname;
static void sid_name(int sid, char *out)
{
    out[0] = 0;
    if (!g_sidname) g_sidname = (fn_sidname)GetProcAddress(GetModuleHandleA("vital.dll"), "sidGetName");
    if (!g_sidname) g_sidname = (fn_sidname)GetProcAddress(GetModuleHandleA("vital.dll"), "?sidGetName@@YAXHPAD@Z");
    if (g_sidname && sid > 0 && sid < 0x2000) {   /* 0.16.21: never let the engine write into a small caller buffer */
        static char big[1024]; big[0] = 0;
        __try { g_sidname(sid, big); } __except (EXCEPTION_EXECUTE_HANDLER) { big[0] = 0; }
        big[sizeof big - 1] = 0; strncpy(out, big, 63);
    }
    out[63] = 0;
}
static void pinv_request(void)
{
    struct ext_pinv m;
    memset(&m, 0, sizeof m); m.h.magic = SYNC_MAGIC; m.h.kind = K_PINV; m.h.seq = GetTickCount();
    sync_send(0, &m, (int)((BYTE *)&m.it - (BYTE *)&m));
    aprint("hostitems: asked the host for its inventory...");
}
static void give_item(int sid, int cnt)
{
    char nm[256]; int me = V.clfocus(10);
    if (!g_invadd || sid <= 0 || sid >= 0x2000 || cnt <= 0 || cnt > 999) { aprint("give SID [COUNT 1-999]"); return; }
    sid_name(sid, nm);
    if (!nm[0]) { aprint("give: no item with SID %d", sid); return; }
    if (sid_is_car_papers(sid)) { aprint("give: %d '%s' is a car's papers, not a car (and crashes the inventory). Use the Cars buttons: cars / bringcar", sid, nm); return; }
    g_invadd((short)me, (short)sid, (unsigned short)cnt, 0);
    aprint("give: %d x %d '%s' added to your inventory (pid %d)", cnt, sid, nm, me);
}
static void find_item(const char *txt)
{
    char nm[256], lo[256], key[128]; int sid, found = 0;
    strncpy(key, txt, sizeof key - 1); key[sizeof key - 1] = 0; _strlwr(key);
    for (sid = 1; sid < 0x2000 && found < 60; sid++) {
        sid_name(sid, nm); if (!nm[0]) continue;
        strcpy(lo, nm); _strlwr(lo);
        if ((!key[0] || strstr(lo, key)) && !sid_is_car_papers(sid)) { aprint("  SID %d  %s", sid, nm); found++; }
    }
    aprint("finditem: %d match(es)%s", found, found >= 60 ? " (first 60 shown)" : "");
}
static void pinv_rx(int host, BYTE *b, int n)
{
    struct ext_pinv *m = (struct ext_pinv *)b, r; int k, me = V.clfocus(10), miss = 0;
    if (n < (int)((BYTE *)&m->it - b)) return;
    if (host) {                                   /* the guest asks: send the host player's items */
        memset(&r, 0, sizeof r); r.h.magic = SYNC_MAGIC; r.h.kind = K_PINV; r.h.seq = m->h.seq;
        if (g_invitem) for (k = 0; k < 0x190 && r.n < PINV_MAX; k++) {
            short sid = 0, cnt = 0; g_invitem((short)me, (short)k, &sid, &cnt);
            if (sid > 0 && cnt > 0) { r.it[r.n][0] = sid; r.it[r.n][1] = cnt; r.n++; }
        }
        sync_send(1, &r, (int)((BYTE *)&r.it[r.n] - (BYTE *)&r));
        logf("host: sent the guest a list of the host's %d inventory entries", r.n);
        return;
    }
    if (m->n < 0 || m->n > PINV_MAX || n < (int)((BYTE *)&m->it[m->n] - b)) return;
    aprint("hostitems: the host has %d kinds of items; ones you do not have:", m->n);
    for (k = 0; k < m->n; k++) {
        char nm[256]; int have = g_invcount ? g_invcount((short)me, m->it[k][0]) : 0;
        if (have > 0) continue;
        sid_name(m->it[k][0], nm);
        aprint("  SID %d  x%d  %s", m->it[k][0], m->it[k][1], nm[0] ? nm : "?");
        miss++;
    }
    aprint("hostitems: %d missing. Add one with: give SID [COUNT]", miss);
}
static void install_01612(BYTE *g, int host)
{
    void **slot = NULL;
    if (!host && GetPrivateProfileIntA("coop", "guest_pays_vendors", 1, g_ini)) {
        slot = find_iat(GetModuleHandleA(NULL), "game.dll", "?gameChangeAmountOfMoney@@YAXHMHM@Z");
        if (!slot) {                                      /* 0.16.13: Xenus.exe imports it by ordinal (72) */
            void *fn = (void *)GetProcAddress((HMODULE)g, "?gameChangeAmountOfMoney@@YAXHMHM@Z");
            if (!fn) fn = (void *)GetProcAddress((HMODULE)g, "gameChangeAmountOfMoney");
            slot = find_iat_ord(GetModuleHandleA(NULL), "game.dll", 72);
            if (slot && (!fn || *slot != fn)) { logf("0.16.13: game.dll ordinal 72 in Xenus.exe is %p, not gameChangeAmountOfMoney %p - not hooked", *slot, fn); slot = NULL; }
        }
        if (slot) o_chmoney = (fn_chmoney)patch_iat(slot, (void *)my_chmoney);
    }
    logf("0.16.12: guest pays vendors %s; admin give/finditem/hostitems ready", host ? "(guest only)" : (slot ? "on" : "NOT hooked"));
}

/* 0.16.16 host crash: t_mhitman::UpdateEnemyInfo (+0x48B75) and t_robot's (+0x76A25) call each enemy's
 * IsSensible (vtable +0xF8) for every unit in the side's enemy list. An entry whose object was removed
 * (a guest re-joining / reloading) is a dangling pointer: the call went into t_entity::readLinkto and
 * crashed. The 8 bytes "mov edx,[ecx]; call [edx+0F8h]" become a call to a check: an enemy counts only
 * if it is still sv_ent[its pid]. */
static int g_enemy_bad;
static int __cdecl enemy_ok(BYTE *e)
{
    int pid;
    if (!e || IsBadReadPtr(e, 0x940)) { g_enemy_bad++; return 0; }
    pid = *(short *)(e + 0x14);
    if (pid <= 0 || pid >= 4096 || (BYTE *)V.sv_ent[pid] != e) { g_enemy_bad++; return 0; }
    {   /* 0.16.18: the same address can hold a NEW object of another kind (not a unit): its slot +0xF8 is
         * then vital's t_entity::readLinkto, which crashed. A unit's IsSensible is game.dll code. */
        BYTE **vt = *(BYTE ***)e, *f, *g = g_game_base;
        if (!g || IsBadReadPtr(vt, 0xFC) || (f = vt[0xF8 / 4], f < g || f >= g + 0x200000)) { g_enemy_bad++; return 0; }
    }
    return 1;
}
__declspec(naked) static void enemy_guard(void)
{
    __asm {
        push ecx
        push ecx
        call enemy_ok
        add esp, 4
        pop ecx
        test eax, eax
        jz bad
        mov edx, dword ptr [ecx]
        jmp dword ptr [edx + 0F8h]
    bad:
        xor eax, eax
        ret
    }
}
static int patch_enemy_site(BYTE *at)
{
    static const BYTE want[] = { 0x8B, 0x11, 0xFF, 0x92, 0xF8, 0x00, 0x00, 0x00 };
    DWORD old;
    if (memcmp(at, want, sizeof want)) return 0;
    VirtualProtect(at, 8, PAGE_EXECUTE_READWRITE, &old);
    at[0] = 0xE8; *(int *)(at + 1) = (int)((BYTE *)enemy_guard - (at + 5)); at[5] = 0x90; at[6] = 0x90; at[7] = 0x90;
    VirtualProtect(at, 8, old, &old); FlushInstructionCache(GetCurrentProcess(), at, 8);
    return 1;
}
/* 0.16.16 guest crash: Xenus.exe GetSidData/HUD read an item's icon with sidGetSmallModel and stop the game
 * ("Model not found") when the model is missing (a car's photo item, i_photo_hummer_gray, that the game has
 * no icon for). A missing icon becomes the game's empty one. */
typedef void (__cdecl *fn_smallmdl)(int sid, char *out);
typedef int (__cdecl *fn_rf2id)(char *name);
static fn_smallmdl o_smallmdl; static fn_rf2id g_rf2id;
static void __cdecl my_smallmdl(int sid, char *out)
{
    static int logs;
    o_smallmdl(sid, out);
    if (out && out[0] && g_rf2id && g_rf2id(out) == -1) {
        if (logs++ < 20) logf("item %d: icon '%s' does not exist - using the empty icon (the game would stop here)", sid, out);
        strcpy(out, "inventory\\i_empty.rf2");
    }
}
static void install_01616(BYTE *g, int host)
{
    int a = 0, b = 0; void **slot; HMODULE v = GetModuleHandleA("vital.dll"), vr = GetModuleHandleA("verender2.dll"); void *fn;
    if (host && GetPrivateProfileIntA("coop", "guard_enemy_lists", 1, g_ini)) { a = patch_enemy_site(g + 0x48B75); b = patch_enemy_site(g + 0x76A25); }
    g_rf2id = vr ? (fn_rf2id)GetProcAddress(vr, "VE_GetRF2Id") : NULL;
    if (!g_rf2id && vr) g_rf2id = (fn_rf2id)GetProcAddress(vr, "_VE_GetRF2Id");
    fn = v ? (void *)GetProcAddress(v, "sidGetSmallModel") : NULL;
    if (!fn && v) fn = (void *)GetProcAddress(v, "?sidGetSmallModel@@YAXHPAD@Z");
    slot = find_iat(GetModuleHandleA(NULL), "vital.dll", "?sidGetSmallModel@@YAXHPAD@Z");
    if (!slot) slot = find_iat_ord(GetModuleHandleA(NULL), "vital.dll", 1062);
    if (slot && fn && *slot == fn && g_rf2id) o_smallmdl = (fn_smallmdl)patch_iat(slot, (void *)my_smallmdl); else slot = NULL;
    logf("0.16.16: AI enemy-list guard %s, missing item icon guard %s", host ? (a && b ? "on" : a || b ? "partly on" : "NOT on (bytes differ)") : "(host only)", slot ? "on" : "NOT on");
}

/* 0.16.16: quest rewards for every player. Rewards are paid in dialogs (dlgQAFinished): money is added to the
 * talking player (+0xAA006 "add [eax+1014Ch],edi"), items are given with stInventoryAdd(clGetFocus(10), sid,
 * count, 0) (+0xA9C47). A dialog runs on the PC of the player who talks, so only that player got them.
 * Both spots now also send the reward (K_REWARD 21) to the others: the host applies it to its own player and
 * passes it on to every guest; a guest applies it to its own player. Each packet goes out 3 times; the
 * receiver keeps the last 32 (origin, seq) pairs and ignores repeats and its own. */
#define K_REWARD 21
#pragma pack(push, 1)
struct ext_reward { struct ext_hdr h; DWORD origin; int type, a, b; };   /* type 1 money a; type 2 item a x b */
#pragma pack(pop)
static int g_rew_on; static DWORD g_rew_origin, g_rew_seq;
static void reward_send(int host, int type, int a, int b, DWORD origin, DWORD seq)
{
    struct ext_reward m; int k;
    memset(&m, 0, sizeof m); m.h.magic = SYNC_MAGIC; m.h.kind = K_REWARD; m.h.seq = seq; m.origin = origin; m.type = type; m.a = a; m.b = b;
    for (k = 0; k < 3; k++) sync_send(host, &m, sizeof m);
}
static void reward_share(int type, int a, int b)
{
    if (!g_rew_on || g_sync == INVALID_SOCKET) return;
    if (!g_rew_origin) g_rew_origin = GetCurrentProcessId() ^ (GetTickCount() << 12);
    reward_send(g_am_host, type, a, b, g_rew_origin, ++g_rew_seq);
    logf("%s: quest reward shared with the other players: %s %d%s", g_am_host ? "host" : "guest", type == 1 ? "money" : "item", a,
         type == 2 ? "" : "");
}
static void reward_rx(int host, BYTE *b, int n)
{
    struct ext_reward *m = (struct ext_reward *)b; static DWORD seen_o[32], seen_s[32]; static int ns; int k, me = V.clfocus(10); BYTE *e;
    if (n < (int)sizeof *m || !g_rew_on) return;
    if (g_rew_origin && m->origin == g_rew_origin) return;           /* our own, passed back by the host */
    for (k = 0; k < 32; k++) if (seen_o[k] == m->origin && seen_s[k] == m->h.seq) return;
    seen_o[ns % 32] = m->origin; seen_s[ns % 32] = m->h.seq; ns++;
    e = local_player();
    if (m->type == 1 && e && m->a > 0 && m->a < 10000000) {
        *(int *)(e + 0x1014C) += m->a;
        logf("%s: quest reward from the other player: money +%d, now %d", host ? "host" : "guest", m->a, *(int *)(e + 0x1014C));
        aprint("quest reward shared: +%d money", m->a);
    } else if (m->type == 2 && g_invadd && m->a > 0 && m->a < 0x2000 && m->b > 0 && m->b < 1000) {
        char nm[256]; sid_name(m->a, nm);
        g_invadd((short)me, (short)m->a, (unsigned short)m->b, 0);
        logf("%s: quest reward from the other player: item %d x%d (%s)", host ? "host" : "guest", m->a, m->b, nm);
        aprint("quest reward shared: %d x %s", m->b, nm[0] ? nm : "item");
    } else return;
    if (host) reward_send(1, m->type, m->a, m->b, m->origin, m->h.seq);   /* pass it on to every guest */
}
static void __cdecl reward_money_c(int amount) { if (amount > 0) reward_share(1, amount, 0); }
__declspec(naked) static void reward_money_stub(void)
{
    __asm {
        add dword ptr [eax + 1014Ch], edi
        pushad
        pushfd
        push edi
        call reward_money_c
        add esp, 4
        popfd
        popad
        ret
    }
}
static void __cdecl reward_item(short pid, short sid, unsigned short cnt, int flag)
{
    if (g_invadd) g_invadd(pid, sid, cnt, flag);
    if (sid > 0 && cnt > 0) reward_share(2, sid, cnt);
}
static void install_rewards(BYTE *g)
{
    static const BYTE money_at[] = { 0x01, 0xB8, 0x4C, 0x01, 0x01, 0x00 };
    BYTE *m = g + 0xAA006, *it = g + 0xA9C47; DWORD old; int okm = 0, oki = 0;
    g_rew_on = GetPrivateProfileIntA("coop", "share_quest_rewards", 1, g_ini);
    if (!g_rew_on) { logf("0.16.16: quest rewards are not shared (share_quest_rewards=0)"); return; }
    if (!memcmp(m, money_at, sizeof money_at)) {
        VirtualProtect(m, 6, PAGE_EXECUTE_READWRITE, &old);
        m[0] = 0xE8; *(int *)(m + 1) = (int)((BYTE *)reward_money_stub - (m + 5)); m[5] = 0x90;
        VirtualProtect(m, 6, old, &old); FlushInstructionCache(GetCurrentProcess(), m, 6); okm = 1;
    }
    if (g_invadd && it[0] == 0xFF && it[1] == 0x15 && !IsBadReadPtr(*(void ***)(it + 2), 4) && **(void ***)(it + 2) == (void *)g_invadd) {
        VirtualProtect(it, 6, PAGE_EXECUTE_READWRITE, &old);
        it[0] = 0xE8; *(int *)(it + 1) = (int)((BYTE *)reward_item - (it + 5)); it[5] = 0x90;
        VirtualProtect(it, 6, old, &old); FlushInstructionCache(GetCurrentProcess(), it, 6); oki = 1;
    }
    logf("0.16.16: quest rewards shared with every player: money %s, items %s", okm ? "on" : "NOT hooked", oki ? "on" : "NOT hooked");
}

/* 0.16.16: the guest's car is kept. The guest drives its own local copies of the map's cars (the host's can
 * not be driven from a guest yet), so after a save / re-join its PC rebuilt the world and the car was back
 * where the map puts it. The car the guest last used (VehicleUse hook, or the car its player sits in) is
 * remembered every 5 s: model (t_car::GetCarModelName), position, angles. The co-op profile stores it
 * ([car] in coop_profile.ini / the save's .ini); after a profile load the guest's own car of that model
 * nearest to the stored spot is moved back there (retried for 60 s while the world fills in). */
typedef int (__fastcall *fn_carmodel)(void *self, void *edx, char *out);
static fn_carmodel g_carmodel; static int g_mycar, g_car_have, g_car_restore; static DWORD g_car_restore_t;
static char g_car_model[64], g_car_restore_model[64]; static float g_car_pos[3], g_car_ang[3], g_car_rpos[3], g_car_rang[3];
static int car_model(BYTE *e, char *out)
{
    static void *ce[256]; static char cn[256][64]; int h = (int)(((DWORD)(INT_PTR)e >> 4) & 255);
    out[0] = 0;
    if (e && ce[h] == e && cn[h][0]) { strcpy(out, cn[h]); return 1; }   /* 0.16.18: it does not always answer twice */
    if (!g_carmodel) { HMODULE g = GetModuleHandleA("game.dll"); if (g) g_carmodel = (fn_carmodel)GetProcAddress(g, "?GetCarModelName@t_car@@QAEHPAD@Z"); }
    if (!g_carmodel || !e || IsBadReadPtr(e, 0x940)) return 0;
    if (!g_ischild || !(*(DWORD *)(e + 8) == 'ecar' || *(DWORD *)(e + 8) == 'taxi' || g_ischild((int)*(DWORD *)(e + 8), 'ecar'))) return 0;   /* 0.16.18 */
    {   /* 0.16.21: the game writes up to 0x200 bytes (model + ":+driver(0,PORT_driver_seat_a)" + light and smoke
         * strings). Callers pass char[64]: a car with a driver overflowed the stack and the /GS check killed the
         * game with no exception and no crash.txt (Salty, right after "my car is"). Big buffer, keep only the
         * model part (up to the first ':'), and leave the game's own "model changed" cache byte (+0x10CC) as it was. */
        static char big[2048]; BYTE keep = e[0x10CC]; char *c;
        big[0] = 0;
        __try { e[0x10CC] = 0xFF; g_carmodel(e, NULL, big); } __except (EXCEPTION_EXECUTE_HANDLER) { big[0] = 0; }
        e[0x10CC] = keep;
        big[sizeof big - 1] = 0;
        if ((c = strchr(big, ':')) != NULL) *c = 0;
        strncpy(out, big, 63);
    }
    out[63] = 0;
    if (out[0]) { ce[h] = e; strcpy(cn[h], out); }
    return out[0] != 0;
}
static int own_vehicle(int p)
{
    BYTE *e = (p > 0 && p < 4096) ? (BYTE *)V.sv_ent[p] : NULL;
    return e && !IsBadReadPtr(e, 0x940) && is_vehicle_type(*(DWORD *)(e + 8)) && (!g_cl_ent || !g_cl_ent[p] || g_cl_ent[p] == (void *)e || p > 0xC00);
}
static void guest_car_tick(void)
{
    static DWORD last; static int logs; DWORD now = GetTickCount(); BYTE *me = local_player(), *e; char m[64]; int k;
    if (now - last < 5000) return;
    last = now;
    if (g_mycar_used && own_vehicle(g_mycar_used)) g_mycar = g_mycar_used;
    if (me) { int in = *(short *)(me + 0x101CE); if (in > 0 && in < 4096 && own_vehicle(in)) g_mycar = in; }
    if (g_mycar && own_vehicle(g_mycar) && car_model(e = (BYTE *)V.sv_ent[g_mycar], m)) {
        float a[3]; abs_pos(e, a);
        if (!g_car_have || strcmp(m, g_car_model) || fabs(a[0] - g_car_pos[0]) + fabs(a[2] - g_car_pos[2]) > 50.0f) {
            if (logs++ < 10 || strcmp(m, g_car_model)) logf("guest: my car is %d '%s' at %.0f %.0f %.0f", g_mycar, m, a[0], a[1], a[2]);
            strcpy(g_car_model, m); for (k = 0; k < 3; k++) { g_car_pos[k] = a[k]; g_car_ang[k] = ((float *)(e + 0x2C))[k]; }
            g_car_have = 1;
        }
    }
    if (g_car_restore && me && *(short *)(me + 0x101CE) > 0) {   /* 0.16.19: the load already put us in our car */
        g_car_restore = 0;
        logf("guest: I am already in car %d after loading - not moving any car", *(short *)(me + 0x101CE));
    }
    if (g_car_restore && now - g_car_restore_t < 60000) {
        int p, best = 0; float bd = 1e30f;
        for (p = 1; p < 4096; p++) {
            float a[3], d;
            if (!own_vehicle(p) || !car_model((BYTE *)V.sv_ent[p], m) || _stricmp(m, g_car_restore_model)) continue;
            abs_pos((BYTE *)V.sv_ent[p], a);
            d = (a[0] - g_car_rpos[0]) * (a[0] - g_car_rpos[0]) + (a[2] - g_car_rpos[2]) * (a[2] - g_car_rpos[2]);
            if (d < bd) { bd = d; best = p; }
        }
        if (best) {
            float a[3], d[3]; e = (BYTE *)V.sv_ent[best]; abs_pos(e, a);
            for (k = 0; k < 3; k++) d[k] = g_car_rpos[k] - a[k];
            d[1] += 30.0f;                                  /* a little above the ground it stood on */
            if (bd > 100.0f * 100.0f) move_ent(e, d);
            for (k = 0; k < 3; k++) if (g_car_rang[k] > -20.0f && g_car_rang[k] < 20.0f) ((float *)(e + 0x2C))[k] = g_car_rang[k];
            g_mycar = best; g_car_restore = 0;
            logf("guest: my car '%s' (%d) put back where I left it (it was %.0f units away)", g_car_restore_model, best, (float)sqrt(bd));
            aprint("your car (%s) is back where you left it", g_car_restore_model);
        }
    } else if (g_car_restore) {
        g_car_restore = 0;
        logf("guest: my car '%s' was not found here - not restored", g_car_restore_model);
        aprint("your car (%s) could not be found in this world", g_car_restore_model);
    }
}
static void car_profile_save(const char *path)
{
    char v[200];
    if (!g_car_have) return;
    WritePrivateProfileStringA("car", "model", g_car_model, path);
    sprintf(v, "%.1f %.1f %.1f %.4f %.4f %.4f", g_car_pos[0], g_car_pos[1], g_car_pos[2], g_car_ang[0], g_car_ang[1], g_car_ang[2]);
    WritePrivateProfileStringA("car", "where", v, path);
}
static void car_profile_load(const char *path)
{
    char v[200];
    if (!GetPrivateProfileIntA("coop", "guest_keeps_car", 1, g_ini)) return;
    if (!GetPrivateProfileStringA("car", "model", "", g_car_restore_model, sizeof g_car_restore_model, path)) return;
    { char *c = strchr(g_car_restore_model, ':'); if (c) *c = 0; }   /* 0.16.21: older saves kept ":+driver" */
    GetPrivateProfileStringA("car", "where", "", v, sizeof v, path);
    if (sscanf(v, "%f %f %f %f %f %f", &g_car_rpos[0], &g_car_rpos[1], &g_car_rpos[2], &g_car_rang[0], &g_car_rang[1], &g_car_rang[2]) != 6) return;
    g_car_restore = 1; g_car_restore_t = GetTickCount();
    strcpy(g_car_model, g_car_restore_model); memcpy(g_car_pos, g_car_rpos, sizeof g_car_pos); memcpy(g_car_ang, g_car_rang, sizeof g_car_ang); g_car_have = 1;
    logf("guest: profile has my car '%s' at %.0f %.0f %.0f - putting it back", g_car_restore_model, g_car_rpos[0], g_car_rpos[1], g_car_rpos[2]);
}

/* 0.16.17: cars in the admin menu. The game has no way to make a new car from the console, and a car's
 * "photo" item (its papers, e.g. i_photo_hummer_gray) is not a car - giving one crashed the inventory. So
 * the menu lists the cars this player can drive (guest: its own copies; host: the host's) and moves the
 * chosen one next to the player who asked. "cars [TEXT]" lists, "bringcar PID|TEXT" brings. */
static int car_usable(int p)
{
    BYTE *e;
    if (*V.mode == 4) return own_vehicle(p);
    e = (p > 0 && p < 4096) ? (BYTE *)V.sv_ent[p] : NULL;
    return e && !IsBadReadPtr(e, 0x940) && is_vehicle_type(*(DWORD *)(e + 8));
}
static void cars_list(const char *filter)
{
    BYTE *me = local_player(); float mp[3] = { 0, 0, 0 }; int p, n = 0; char m[64], lo[64], key[64];
    if (me) abs_pos(me, mp);
    strncpy(key, filter ? filter : "", 63); key[63] = 0; _strlwr(key);
    for (p = 1; p < 4096 && n < 80; p++) {
        float a[3]; char nm[5];
        if (!car_usable(p)) continue;
        if (!car_model((BYTE *)V.sv_ent[p], m)) { tname(*(DWORD *)((BYTE *)V.sv_ent[p] + 8), nm); sprintf(m, "(%s)", nm); }
        strcpy(lo, m); _strlwr(lo);
        if (key[0] && !strstr(lo, key)) continue;
        abs_pos((BYTE *)V.sv_ent[p], a);
        aprint("  CAR %d  %s  %.0f m away", p, m, sqrt((a[0] - mp[0]) * (a[0] - mp[0]) + (a[2] - mp[2]) * (a[2] - mp[2])) / 100.0);
        n++;
    }
    aprint("cars: %d you can bring%s. Pick one and press 'Bring car here' (or: bringcar PID)", n, n >= 80 ? " (first 80)" : "");
}
static void car_bring(const char *arg)
{
    BYTE *me = local_player(), *e; float mp[3], a[3], d[3], yaw; int p = atoi(arg), k, best = 0; char m[64], lo[64], key[64];
    if (!me) { aprint("bringcar: no local player"); return; }
    abs_pos(me, mp);
    if (p <= 0) {                                         /* by name: the nearest one */
        float bd = 1e30f; strncpy(key, arg, 63); key[63] = 0; _strlwr(key);
        for (k = 1; k < 4096; k++) {
            if (!car_usable(k) || !car_model((BYTE *)V.sv_ent[k], m)) continue;
            strcpy(lo, m); _strlwr(lo); if (key[0] && !strstr(lo, key)) continue;
            abs_pos((BYTE *)V.sv_ent[k], a);
            if ((a[0] - mp[0]) * (a[0] - mp[0]) + (a[2] - mp[2]) * (a[2] - mp[2]) < bd) { bd = (a[0] - mp[0]) * (a[0] - mp[0]) + (a[2] - mp[2]) * (a[2] - mp[2]); best = k; }
        }
        p = best;
    }
    if (!car_usable(p)) { aprint("bringcar: %s is not a car you can bring here (list them with: cars)", arg); return; }
    e = (BYTE *)V.sv_ent[p];
    if (!car_model(e, m)) strcpy(m, "car");
    yaw = ((float *)(me + 0x2C))[1];
    abs_pos(e, a);
    d[0] = mp[0] + 350.0f * (float)cos(yaw) - a[0];          /* beside the player, a little above the ground */
    d[1] = mp[1] + 80.0f - a[1];
    d[2] = mp[2] - 350.0f * (float)sin(yaw) - a[2];
    move_ent(e, d);
    ((float *)(e + 0x2C))[0] = 0.0f; ((float *)(e + 0x2C))[2] = 0.0f;
    if (yaw > -20.0f && yaw < 20.0f) ((float *)(e + 0x2C))[1] = yaw;
    if (*V.mode == 4) g_mycar = p; else car_unlock(e);
    logf("%s: brought car %d '%s' next to me (it was %.0f m away)", *V.mode == 4 ? "guest" : "host", p, m,
         sqrt(d[0] * d[0] + d[2] * d[2]) / 100.0);
    aprint("bringcar: %s (%d) is next to you", m, p);
}
static int sid_is_car_papers(int sid)
{
    static fn_smallmdl sm; char b[256];
    if (!sm) { HMODULE v = GetModuleHandleA("vital.dll"); sm = (fn_smallmdl)GetProcAddress(v, "sidGetSmallModel"); if (!sm) sm = (fn_smallmdl)GetProcAddress(v, "?sidGetSmallModel@@YAXHPAD@Z"); }
    if (!sm || sid <= 0 || sid >= 0x2000) return 0;
    b[0] = 0; __try { (o_smallmdl ? o_smallmdl : sm)(sid, b); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    b[255] = 0; _strlwr(b);
    return strstr(b, "i_photo_") != NULL;
}

/* ==== 0.16.18: spawn anything / shared cars ===============================================================
 * Every object a map part creates goes through stCreateEntity(sm, buffer); the buffer is a named-field list
 * ("pid", "the origin" relative to map part sm, "the angles", model, ...). One copy per (kind, model) is kept
 * as a template while the map loads. Spawning = copy of a template, "the origin" set to the spot next to the
 * player (converted to that map part with LocalToWindowOrigin), passed to the real stCreateEntity with a map
 * part number > 0, so t_entity::read gives it a NEW pid (EN_GetFreePID).
 *  - vehicles are made by the PC that asks (a guest can only drive its own objects); anything else is made
 *    by the host (the guest asks with K_SPAWN 23), so both see it.
 *  - shared cars (K_CARX 22): a guest that uses a host car asks for it; the host takes its car out of the world
 *    and the guest makes the same model at the same spot, which it can drive. "Return car" does the reverse:
 *    the host makes the guest's car again and the guest removes its copy. */
typedef long (__cdecl *fn_pwl)(BYTE *);
typedef void (__cdecl *fn_pwsetv)(BYTE *, char *, float *);
typedef void (__cdecl *fn_pwsetl)(BYTE *, char *, long);
typedef void (__cdecl *fn_pwstr)(BYTE *, char *);
typedef int (__cdecl *fn_pwvalid)(BYTE *);
typedef void (__fastcall *fn_l2w)(void *sm, void *edx, float *in, float *out);
#define TM_MAX 600
struct spawn_tmpl { DWORD type; int sm, len; char model[128]; BYTE *buf; int partial; };   /* partial: built with write(), not the map's own data */
static struct spawn_tmpl g_tml[TM_MAX]; static int g_ntml, g_spawn_on = -1;
static fn_pwl g_pwsize; static fn_pwsetv g_pwsetv, g_pwgetv; static fn_pwsetl g_pwsetl; static fn_pwstr g_pwmodel; static fn_pwvalid g_pwvalid;
static fn_l2w g_l2w; static void **g_smptr;   /* SmPtr IS the array of map parts */
static FARPROC vproc(HMODULE v, const char *a, const char *b) { FARPROC f = GetProcAddress(v, a); return f ? f : GetProcAddress(v, b); }
static int spawn_init(void)
{
    HMODULE v = GetModuleHandleA("vital.dll");
    if (g_spawn_on >= 0) return g_spawn_on;
    g_spawn_on = 0;
    if (!v || !GetPrivateProfileIntA("coop", "spawn_menu", 1, g_ini)) return 0;
    g_pwsize = (fn_pwl)vproc(v, "pwGetBufferSize", "?pwGetBufferSize@@YAJPAE@Z");
    g_pwsetv = (fn_pwsetv)vproc(v, "pwSetBufferVector", "?pwSetBufferVector@@YAXPAEPADQAM@Z");
    g_pwgetv = (fn_pwsetv)vproc(v, "pwGetBufferVector", "?pwGetBufferVector@@YAXPAEPADQAM@Z");
    g_pwsetl = (fn_pwsetl)vproc(v, "pwSetBufferLong", "?pwSetBufferLong@@YAXPAEPADJ@Z");
    g_pwmodel = (fn_pwstr)vproc(v, "pwGetDrawModel", "?pwGetDrawModel@@YAXPAEPAD@Z");
    g_pwvalid = (fn_pwvalid)vproc(v, "pwIsBufferValid", "?pwIsBufferValid@@YAHPAE@Z");
    g_l2w = (fn_l2w)GetProcAddress(v, "?LocalToWindowOrigin@t_staticmesh@@QAEXQAM0@Z");
    g_smptr = (void **)GetProcAddress(v, "?SmPtr@@3PAPAVt_staticmesh@@A");
    g_spawn_on = g_pwsize && g_pwsetv && g_pwgetv && g_pwsetl && g_pwmodel && g_pwvalid && g_l2w && g_smptr && g_buftype2;
    logf("0.16.18: spawn templates %s", g_spawn_on ? "recorded while the map loads" : "OFF (engine functions not found)");
    return g_spawn_on;
}
static int spawn_wanted(DWORD t)
{
    return is_vehicle_type(t) || dedupe_type(t) || t == 'ecrt' || t == 'boat' || t == 'item' || t == 'eitm' || t == 'wpon';
}
static void spawn_record(int sm, BYTE *buf)
{
    DWORD t; char m[256]; int k; long len;
    if (spawn_init() <= 0 || g_ntml >= TM_MAX || !buf || sm <= 0) return;
    __try {
        if (!g_pwvalid(buf)) return;
        t = (DWORD)g_buftype2(buf);
        if (!spawn_wanted(t) || t == 'body') return;
        m[0] = 0; g_pwmodel(buf, m); m[127] = 0;
        if (!m[0]) return;
        for (k = 0; k < g_ntml; k++) if (g_tml[k].type == t && !_stricmp(g_tml[k].model, m)) return;
        len = g_pwsize(buf);
        if (len <= 0 || len > 65536) return;
        g_tml[g_ntml].buf = (BYTE *)malloc(len);
        if (!g_tml[g_ntml].buf) return;
        memcpy(g_tml[g_ntml].buf, buf, len);
        g_tml[g_ntml].type = t; g_tml[g_ntml].sm = sm; g_tml[g_ntml].len = len; strcpy(g_tml[g_ntml].model, m); g_tml[g_ntml].partial = 0;
        g_ntml++;
    } __except (EXCEPTION_EXECUTE_HANDLER) { }
}
/* templates from what exists now: a save's objects come from the save file, not from map data, so after a
 * Load almost nothing was recorded. pwNewInitBuffer(type) + the object's own write() (vtable slot found at
 * run time: the one holding t_entity/t_unit/t_walkunit/t_npc/t_car::write) gives the same buffer the map has. */
typedef BYTE *(__cdecl *fn_pwnew)(int);
typedef void (__fastcall *fn_ewrite)(void *self, void *edx, BYTE *buf);
static int g_write_idx = -1;
static void find_write_idx(void)
{
    HMODULE v = GetModuleHandleA("vital.dll"), g = GetModuleHandleA("game.dll"); FARPROC w[6]; int p, i, k;
    if (g_write_idx >= 0 || !v || !g) return;
    w[0] = GetProcAddress(v, "?write@t_entity@@UAEXPAE@Z"); w[1] = GetProcAddress(g, "?write@t_unit@@UAEXPAE@Z");
    w[2] = GetProcAddress(g, "?write@t_walkunit@@UAEXPAE@Z"); w[3] = GetProcAddress(g, "?write@t_npc@@UAEXPAE@Z");
    w[4] = GetProcAddress(g, "?write@t_car@@UAEXPAE@Z"); w[5] = GetProcAddress(g, "?write@t_mhitman@@UAEXPAE@Z");
    for (p = 1; p < 4096 && g_write_idx < 0; p++) {
        BYTE *e = (BYTE *)V.sv_ent[p]; FARPROC *vt;
        if (!e || IsBadReadPtr(e, 12)) continue;
        vt = *(FARPROC **)e; if (IsBadReadPtr(vt, 64 * 4)) continue;
        for (i = 1; i < 64 && g_write_idx < 0; i++) for (k = 0; k < 6; k++) if (w[k] && vt[i] == w[k]) { g_write_idx = i; break; }
    }
    logf("0.16.18: object write() is vtable slot %d", g_write_idx);
}
static void spawn_from_world(void)
{
    static fn_pwnew pwnew; HMODULE v = GetModuleHandleA("vital.dll"); int p, k, added = 0; char m[256];
    if (spawn_init() <= 0) return;
    if (!pwnew) pwnew = (fn_pwnew)vproc(v, "pwNewInitBuffer", "?pwNewInitBuffer@@YAPAEH@Z");
    find_write_idx();
    if (!pwnew || g_write_idx < 0) return;
    for (p = 1; p < 4096 && g_ntml < TM_MAX; p++) {
        BYTE *e = (BYTE *)V.sv_ent[p], *buf; DWORD t; int sm; long len;
        if (!e && *V.mode == 4 && g_cl_ent && g_cl_ent[p] && !IsBadReadPtr(g_cl_ent[p], 0x940) && is_vehicle_type(*(DWORD *)((BYTE *)g_cl_ent[p] + 8)))
            e = (BYTE *)g_cl_ent[p];                        /* guest: the host's cars too (for borrowing) */
        if (!e || IsBadReadPtr(e, 0x940)) continue;
        t = *(DWORD *)(e + 8);
        if (!spawn_wanted(t) || t == 'body' || t == 0x706C6179) continue;
        if (*V.mode == 4 && V.sv_ent[p] && g_cl_ent && g_cl_ent[p] && g_cl_ent[p] != (void *)e && p <= 0xC00) continue;
        sm = *(short *)(e + 0x16); if (sm < 0) sm = -sm;
        __try {
            buf = pwnew((int)t); if (!buf) continue;
            ((fn_ewrite)(*(FARPROC **)e)[g_write_idx])(e, NULL, buf);
            if (!g_pwvalid(buf)) continue;
            m[0] = 0; g_pwmodel(buf, m); m[127] = 0;
            if (!m[0]) continue;
            for (k = 0; k < g_ntml; k++) if (g_tml[k].type == t && !_stricmp(g_tml[k].model, m)) break;
            if (k < g_ntml) continue;
            len = g_pwsize(buf); if (len <= 0 || len > 65536) continue;
            g_tml[g_ntml].buf = (BYTE *)malloc(len); if (!g_tml[g_ntml].buf) continue;
            memcpy(g_tml[g_ntml].buf, buf, len);
            g_tml[g_ntml].type = t; g_tml[g_ntml].sm = sm > 0 ? sm : 1; g_tml[g_ntml].len = len; strcpy(g_tml[g_ntml].model, m); g_tml[g_ntml].partial = 1;
            g_ntml++; added++;
        } __except (EXCEPTION_EXECUTE_HANDLER) { static int el; if (el++ < 5) logf("spawn: could not copy object %d", p); }
    }
    if (added) logf("spawn: %d new templates from the objects in the world (%d in all)", added, g_ntml);
}
static void tmpl_label(int i, char *out)          /* "alfaromeo_taxi (car)" */
{
    char m[128], *a, *b, *c, nm[5]; const char *kind;
    DWORD t = g_tml[i].type;
    strcpy(m, g_tml[i].model); _strlwr(m);
    a = strstr(m, ".skn") ? strstr(m, ".skn") : strstr(m, ".rf2");   /* the skin (variant) or the first model file */
    if (a) { *a = 0; b = a; while (b > m && b[-1] != '\\' && b[-1] != ';' && b[-1] != ':') b--; }
    else { b = strrchr(m, '\\') ? strrchr(m, '\\') + 1 : m; if ((c = strchr(b, ';')) != NULL) *c = 0; }
    if (*b == '(') b++;
    kind = is_vehicle_type(t) ? "vehicle" : (t == 'enpc' || t == 'mhtm' || (g_ischild && g_ischild((int)t, 0x77756E74))) ? "person" : dedupe_type(t) ? "animal" : "object";
    tname(t, nm);
    sprintf(out, "%s (%s %s)", b[0] ? b : "?", kind, nm);
}
static int tmpl_find(DWORD type, const char *model)
{
    int k; char a[128], b[128], *x;
    for (k = 0; k < g_ntml; k++) if ((!type || g_tml[k].type == type) && !_stricmp(g_tml[k].model, model)) return k;
    strncpy(a, model, 127); a[127] = 0; if ((x = strchr(a, ';')) != NULL) *x = 0;
    for (k = 0; k < g_ntml; k++) {
        strcpy(b, g_tml[k].model); if ((x = strchr(b, ';')) != NULL) *x = 0;
        if ((!type || g_tml[k].type == type) && !_stricmp(a, b)) return k;
    }
    return -1;
}
static int sm_loaded(int sm) { return sm > 0 && sm < 4096 && !IsBadReadPtr(&g_smptr[sm], 4) && g_smptr[sm] && !IsBadReadPtr(g_smptr[sm], 16); }
/* make template i at absolute position pos, facing yaw; returns the new pid (0 = failed) */
static int spawn_make(int i, const float *pos, float yaw)
{
    static BYTE before[4096]; BYTE *copy; float o0[3] = { 0, 0, 0 }, smo[3], loc[3], ang[3]; int sm, p, best = 0; float bd = 1e30f;
    if (spawn_init() <= 0 || i < 0 || i >= g_ntml || !o_mapcreate) return 0;
    sm = g_tml[i].sm;
    if (!sm_loaded(sm)) {                                   /* the map part of the nearest object here */
        float d0 = 1e30f; sm = 0;
        for (p = 1; p < 4096; p++) {
            BYTE *e = (BYTE *)V.sv_ent[p]; float a[3], d; int s2;
            if (!e || IsBadReadPtr(e, 0x30)) continue;
            s2 = *(short *)(e + 0x16); if (s2 < 0) s2 = -s2;
            if (!sm_loaded(s2)) continue;
            abs_pos(e, a); d = (a[0] - pos[0]) * (a[0] - pos[0]) + (a[2] - pos[2]) * (a[2] - pos[2]);
            if (d < d0) { d0 = d; sm = s2; }
        }
        if (!sm) { logf("spawn: no loaded map part to put it in"); return 0; }
    }
    __try { g_l2w(g_smptr[sm], NULL, o0, smo); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    loc[0] = pos[0] - (g_worigin ? g_worigin[0] : 0) - smo[0];
    loc[1] = pos[1] - (g_worigin ? g_worigin[1] : 0) - smo[1];
    loc[2] = pos[2] - (g_worigin ? g_worigin[2] : 0) - smo[2];
    copy = (BYTE *)malloc(g_tml[i].len); if (!copy) return 0;       /* kept: an object may keep pointers into it */
    memcpy(copy, g_tml[i].buf, g_tml[i].len);
    for (p = 0; p < 4096; p++) before[p] = V.sv_ent[p] != NULL;
    __try {
        g_pwsetl(copy, "pid", 0);
        g_pwsetv(copy, "the origin", loc);
        g_pwgetv(copy, "the angles", ang); ang[1] = yaw; g_pwsetv(copy, "the angles", ang);
        o_mapcreate(sm, copy);
    } __except (EXCEPTION_EXECUTE_HANDLER) { logf("spawn: the game refused template %d", i); return 0; }
    for (p = 1; p < 4096; p++) {
        BYTE *e = (BYTE *)V.sv_ent[p]; float a[3], d;
        if (before[p] || !e || IsBadReadPtr(e, 0x30)) continue;
        abs_pos(e, a); d = (a[0] - pos[0]) * (a[0] - pos[0]) + (a[2] - pos[2]) * (a[2] - pos[2]);
        if (d < bd) { bd = d; best = p; }
    }
    return best;
}
static void spot_near_me(float *pos, float *yaw, float dist)
{
    BYTE *me = local_player(); pos[0] = pos[1] = pos[2] = 0; *yaw = 0;
    if (!me) return;
    abs_pos(me, pos); *yaw = ((float *)(me + 0x2C))[1];
    if (!(*yaw > -20.0f && *yaw < 20.0f)) *yaw = 0;
    pos[0] += dist * (float)cos(*yaw); pos[2] -= dist * (float)sin(*yaw); pos[1] += 60.0f;
}
static void spawn_list(const char *filter)
{
    char key[64], l[200], lo[200]; int k, n = 0;
    if (spawn_init() <= 0) { aprint("spawn: not available (spawn_menu=0 or engine functions missing)"); return; }
    spawn_from_world();
    strncpy(key, filter ? filter : "", 63); key[63] = 0; _strlwr(key);
    for (k = 0; k < g_ntml && n < 150; k++) {
        tmpl_label(k, l); strcpy(lo, l); _strlwr(lo);
        if (key[0] && !strstr(lo, key)) continue;
        aprint("  SPAWN %d  %s", k, l); n++;
    }
    aprint("spawn: %d of %d things%s. Pick one and press 'Spawn here' (or: spawn NUMBER)", n, g_ntml, n >= 150 ? " (first 150 - type a filter)" : "");
}
#define K_SPAWN 23
#define K_CARX 22
#pragma pack(push, 1)
struct ext_spawn { struct ext_hdr h; DWORD type; char model[128]; float pos[3], yaw; };
struct ext_carx { struct ext_hdr h; int op, pid; DWORD type; char model[128]; float pos[3], ang[3]; };
#pragma pack(pop)
/* 0.16.19: UseCommand(get in) refuses a car without +0x930 bit 0x40 (the player's own car) or one whose key
 * (+0xB40, "Key SID") the player lacks - that is how the game locks cars that were not bought. Cars handed
 * out by the admin menu / shared with the guest are made the players' own. Host only (server cars). */
static void car_unlock(BYTE *c)
{
    if (!c || IsBadWritePtr(c + 0x930, 4) || IsBadWritePtr(c + 0xB40, 2)) return;
    *(DWORD *)(c + 0x930) |= 0x40; *(short *)(c + 0xB40) = 0;
}
/* host: move the nearest existing car of this model to pos (absolute) and unlock it */
static int host_bring_model(DWORD type, const char *model, const float *pos, float yaw)
{
    int p, best = 0; float bd = 1e30f, a[3], d[3]; char m[64]; BYTE *e;
    for (p = 1; p <= 0xC00; p++) {
        float dd;
        e = (BYTE *)V.sv_ent[p];
        if (!e || IsBadReadPtr(e, 0x1200) || *(DWORD *)(e + 8) != type || *(short *)(e + 0xC60)) continue;
        if (!car_model(e, m) || _stricmp(m, model)) continue;
        abs_pos(e, a); dd = (a[0] - pos[0]) * (a[0] - pos[0]) + (a[2] - pos[2]) * (a[2] - pos[2]);
        if (dd < bd) { bd = dd; best = p; }
    }
    if (!best) return 0;
    e = (BYTE *)V.sv_ent[best]; abs_pos(e, a);
    d[0] = pos[0] - a[0]; d[1] = pos[1] + 80.0f - a[1]; d[2] = pos[2] - a[2];
    move_ent(e, d);
    ((float *)(e + 0x2C))[0] = 0.0f; ((float *)(e + 0x2C))[2] = 0.0f; if (yaw > -20.0f && yaw < 20.0f) ((float *)(e + 0x2C))[1] = yaw;
    car_unlock(e);
    logf("spawn: brought car %d '%s' (%.0f m away) and unlocked it", best, model, (float)sqrt(bd) / 100.0f);
    return best;
}

/* ==== 0.16.20: brand-new cars, the way the game's own traffic makes them ===================================
 * carNewFrame (game +0xA7740) creates a traffic car with: pid = EN_GetFreePID(1), buf = pwNewInitBuffer('ecar'),
 * "pid", "flags" 0, "the origin" (window coordinates, map part 0), "mode" 3, "Scenary ID" = the car's SID,
 * "mass" 10, "air resist" 0.1, "surf resist" 1, "energy save" 0.2, "Init State", "Init WpPID", then
 * stCreateEntity(0, buf) and pwDeleteInitBuffer(buf). The SID gives model, look and handling - the field the old
 * copies lacked (invisible). Every SID whose model lives in vehicles\ is offered. The new car is made the
 * players' own (unlocked, car_unlock). Only the host creates; a guest asks the host (K_SPAWN, model "SID:n"). */
typedef void (__cdecl *fn_sidmodel)(int sid, char *out);
typedef void (__cdecl *fn_pwsetf)(BYTE *, char *, float);
typedef BYTE *(__cdecl *fn_pwnew2)(int);
typedef void (__cdecl *fn_pwdel)(BYTE *);
typedef long (__cdecl *fn_freepid)(int);
static short g_vsid[512]; static int g_nvsid = -1;
static void vsid_scan(void)
{
    static fn_sidmodel sm; HMODULE v = GetModuleHandleA("vital.dll"); int sid; char m[512], lo[512];
    if (g_nvsid >= 0) return;
    g_nvsid = 0;
    if (!sm) sm = (fn_sidmodel)vproc(v, "sidGetModel", "?sidGetModel@@YAXHPAD@Z");
    if (!sm) { logf("newcar: sidGetModel not found"); return; }
    for (sid = 1; sid < 0x2000 && g_nvsid < 512; sid++) {
        m[0] = 0; __try { sm(sid, m); } __except (EXCEPTION_EXECUTE_HANDLER) { m[0] = 0; }
        m[511] = 0; strcpy(lo, m); _strlwr(lo);
        if (!strstr(lo, "vehicles\\") || strstr(lo, "i_photo") || strstr(lo, "inventory\\")) continue;
        g_vsid[g_nvsid++] = (short)sid;
    }
    logf("newcar: %d vehicle SIDs in the game data", g_nvsid);
}
static void vsid_label(int sid, char *out)
{
    static fn_sidmodel sm; char nm[64], m[512], *a, *b;
    if (!sm) sm = (fn_sidmodel)vproc(GetModuleHandleA("vital.dll"), "sidGetModel", "?sidGetModel@@YAXHPAD@Z");
    sid_name(sid, nm); m[0] = 0; if (sm) __try { sm(sid, m); } __except (EXCEPTION_EXECUTE_HANDLER) { m[0] = 0; }
    m[511] = 0; _strlwr(m);
    a = strstr(m, ".skn") ? strstr(m, ".skn") : strstr(m, ".rf2"); if (a) *a = 0;
    b = a ? a : m + strlen(m); while (b > m && b[-1] != '\\' && b[-1] != ';' && b[-1] != ':') b--;
    sprintf(out, "%s (%s)", nm[0] ? nm : "?", b);
}
struct nc_ent { short sid; char l[120]; };
static int nc_cmp(const void *a, const void *b) { return _stricmp(((const struct nc_ent *)a)->l, ((const struct nc_ent *)b)->l); }
static void newcar_list(const char *filter)
{
    static struct nc_ent all[512]; char key[64], lo[120]; int k, n = 0, shown = 0;
    vsid_scan();
    strncpy(key, filter ? filter : "", 63); key[63] = 0; _strlwr(key);
    for (k = 0; k < g_nvsid && n < 512; k++) {
        int j, dup = 0;
        vsid_label(g_vsid[k], all[n].l); all[n].l[119] = 0;
        { char *bar; while ((bar = strchr(all[n].l, '|')) != NULL) *bar = ' '; }
        strcpy(lo, all[n].l); _strlwr(lo);
        if (key[0] && !strstr(lo, key)) continue;
        for (j = 0; j < n; j++) if (!_stricmp(all[j].l, all[n].l)) { dup = 1; break; }   /* same name and model: listed once */
        if (dup) continue;
        all[n].sid = g_vsid[k]; n++;
    }
    qsort(all, n, sizeof all[0], nc_cmp);
    for (k = 0; k < n; k++) { aprint("  NEWCAR %d  %s", all[k].sid, all[k].l); shown++; }
    aprint("newcars: %d kinds of vehicle (%d game entries). Pick one and press 'Spawn car here' (or: newcar SID)", shown, g_nvsid);
}
static int newcar_make(int sid, const float *pos, float yaw)        /* host; pos absolute */
{
    static fn_pwnew2 pwnew; static fn_pwdel pwdel; static fn_pwsetf pwsetf; static fn_freepid freepid;
    HMODULE v = GetModuleHandleA("vital.dll"); BYTE *b, *e; float w[3], ang[3] = { 0, 0, 0 }; long pid; char l[200];
    static fn_mapcreate mk; if (*V.mode != 3 || spawn_init() <= 0) return 0;
    if (!mk) mk = o_mapcreate ? o_mapcreate : (fn_mapcreate)vproc(GetModuleHandleA("vital.dll"), "stCreateEntity", "?stCreateEntity@@YAXHPAE@Z");
    if (!pwnew) pwnew = (fn_pwnew2)vproc(v, "pwNewInitBuffer", "?pwNewInitBuffer@@YAPAEH@Z");
    if (!pwdel) pwdel = (fn_pwdel)vproc(v, "pwDeleteInitBuffer", "?pwDeleteInitBuffer@@YAXPAE@Z");
    if (!pwsetf) pwsetf = (fn_pwsetf)vproc(v, "pwSetBufferFloat", "?pwSetBufferFloat@@YAXPAEPADM@Z");
    if (!freepid) freepid = (fn_freepid)vproc(v, "EN_GetFreePID", "?EN_GetFreePID@@YAJH@Z");
    if (!pwnew || !pwdel || !pwsetf || !freepid) { logf("newcar: engine functions missing"); return 0; }
    w[0] = pos[0] - (g_worigin ? g_worigin[0] : 0); w[1] = pos[1] + 100.0f - (g_worigin ? g_worigin[1] : 0); w[2] = pos[2] - (g_worigin ? g_worigin[2] : 0);
    ang[1] = yaw;
    __try {
        pid = freepid(2);   /* 0.16.21: GLOBAL pid - a local one (1, as traffic uses) is never sent to guests */
        if (pid <= 0 || pid > 0xC00) { logf("newcar: no free pid"); return 0; }
        b = pwnew('ecar'); if (!b) return 0;
        g_pwsetl(b, "pid", pid);
        g_pwsetl(b, "flags", 0);
        g_pwsetv(b, "the origin", w);
        g_pwsetv(b, "the angles", ang);
        g_pwsetl(b, "mode", 3);
        g_pwsetl(b, "Scenary ID", sid);
        pwsetf(b, "mass", 10.0f);
        pwsetf(b, "air resist", 0.1f);
        pwsetf(b, "surf resist", 1.0f);
        pwsetf(b, "energy save", 0.2f);
        g_pwsetl(b, "Init State", 0);
        if (!mk) { pwdel(b); return 0; }
        mk(0, b);
        pwdel(b);
    } __except (EXCEPTION_EXECUTE_HANDLER) { logf("newcar: creating SID %d faulted", sid); return 0; }
    e = (BYTE *)V.sv_ent[pid];
    vsid_label(sid, l);
    if (!e) { logf("newcar: SID %d '%s' - nothing was created at pid %ld", sid, l, pid); return 0; }
    car_unlock(e);
    logf("newcar: SID %d '%s' created as pid %ld (type %.4s), unlocked", sid, l, pid, (char *)(e + 8));
    return (int)pid;
}
static void newcar_cmd(const char *arg)
{
    int sid = atoi(arg), k, p; float pos[3], yaw; char l[200], key[64];
    vsid_scan();
    if (sid <= 0 && arg[0]) {                                  /* by name: the first match */
        strncpy(key, arg, 63); key[63] = 0; _strlwr(key);
        for (k = 0; k < g_nvsid; k++) { vsid_label(g_vsid[k], l); _strlwr(l); if (strstr(l, key)) { sid = g_vsid[k]; break; } }
    }
    for (k = 0; k < g_nvsid && g_vsid[k] != sid; k++) ;
    if (sid <= 0 || k >= g_nvsid) { aprint("newcar SID|NAME (list them with: newcars TEXT)"); return; }
    spot_near_me(pos, &yaw, 450.0f);
    vsid_label(sid, l);
    if (*V.mode == 4) {
        struct ext_spawn m; memset(&m, 0, sizeof m); m.h.magic = SYNC_MAGIC; m.h.kind = K_SPAWN; m.h.seq = GetTickCount();
        m.type = 'ecar'; sprintf(m.model, "SID:%d", sid); memcpy(m.pos, pos, sizeof pos); m.yaw = yaw;
        sync_send(0, &m, sizeof m);
        aprint("newcar: asked the host to make a %s next to you", l);
        return;
    }
    p = newcar_make(sid, pos, yaw);
    if (p) aprint("newcar: %s made next to you (pid %d), unlocked", l, p); else aprint("newcar: %s could not be made (see log)", l);
}
static void spawn_cmd(const char *arg)
{
    int i = atoi(arg), p; float pos[3], yaw; char l[200];
    if (spawn_init() <= 0) { aprint("spawn: not available"); return; }
    if (!g_ntml) spawn_from_world();
    if (arg[0] && !isdigit((unsigned char)arg[0])) {         /* by name: the first match */
        char key[64], lo[200]; int k; strncpy(key, arg, 63); key[63] = 0; _strlwr(key); i = -1;
        for (k = 0; k < g_ntml; k++) { tmpl_label(k, lo); _strlwr(lo); if (strstr(lo, key)) { i = k; break; } }
    }
    if (i < 0 || i >= g_ntml || !arg[0]) { aprint("spawn NUMBER|NAME (list with: spawnlist TEXT)"); return; }
    spot_near_me(pos, &yaw, is_vehicle_type(g_tml[i].type) ? 400.0f : 200.0f);
    tmpl_label(i, l);
    if (*V.mode == 4 && (!is_vehicle_type(g_tml[i].type) || g_tml[i].partial)) {   /* the host makes / brings it */
        struct ext_spawn m; memset(&m, 0, sizeof m); m.h.magic = SYNC_MAGIC; m.h.kind = K_SPAWN; m.h.seq = GetTickCount();
        m.type = g_tml[i].type; strcpy(m.model, g_tml[i].model); memcpy(m.pos, pos, sizeof pos); m.yaw = yaw;
        sync_send(0, &m, sizeof m);
        aprint("spawn: asked the host to make %s next to you", l);
        return;
    }
    if (is_vehicle_type(g_tml[i].type) && g_tml[i].partial) {   /* 0.16.19: a car rebuilt from write() was invisible and locked */
        p = host_bring_model(g_tml[i].type, g_tml[i].model, pos, yaw);
        if (p) aprint("spawn: %s (pid %d) brought next to you, unlocked", l, p); else aprint("spawn: no %s in this world to bring", l);
        return;
    }
    p = spawn_make(i, pos, yaw);
    if (p && is_vehicle_type(g_tml[i].type) && V.sv_ent[p]) car_unlock((BYTE *)V.sv_ent[p]);
    if (p) { aprint("spawn: %s made next to you (pid %d)", l, p); logf("spawn: %s -> pid %d", l, p); if (*V.mode == 4) g_mycar = p; }
    else aprint("spawn: %s could not be made here", l);
}
static void spawn_rx(BYTE *b, int n)                     /* host: a guest wants something */
{
    struct ext_spawn *m = (struct ext_spawn *)b; int i, p; char l[200];
    if (n < (int)sizeof *m) return;
    m->model[127] = 0;
    if (!strncmp(m->model, "SID:", 4)) { p = newcar_make(atoi(m->model + 4), m->pos, m->yaw); logf("newcar: guest asked for SID %s -> pid %d", m->model + 4, p); return; }
    i = tmpl_find(m->type, m->model);
    if (i < 0) { spawn_from_world(); i = tmpl_find(m->type, m->model); }
    if (i < 0) { logf("spawn: guest asked for %s, which this world has no template of", m->model); return; }
    tmpl_label(i, l);
    if (is_vehicle_type(g_tml[i].type) && g_tml[i].partial) { p = host_bring_model(g_tml[i].type, g_tml[i].model, m->pos, m->yaw); logf("spawn: guest asked for %s -> brought car %d", l, p); return; }
    p = spawn_make(i, m->pos, m->yaw);
    if (p && is_vehicle_type(g_tml[i].type) && V.sv_ent[p]) car_unlock((BYTE *)V.sv_ent[p]);
    logf("spawn: guest asked for %s -> pid %d", l, p);
}
/* ---- shared cars */
static int g_carx_pend; static DWORD g_carx_t;
static void carx_send(int host, int op, int pid, DWORD type, const char *model, const float *pos, const float *ang)
{
    struct ext_carx m; memset(&m, 0, sizeof m); m.h.magic = SYNC_MAGIC; m.h.kind = K_CARX; m.h.seq = GetTickCount();
    m.op = op; m.pid = pid; m.type = type; strncpy(m.model, model ? model : "", 127);
    if (pos) memcpy(m.pos, pos, sizeof m.pos); if (ang) memcpy(m.ang, ang, sizeof m.ang);
    sync_send(host, &m, sizeof m);
}
static void car_borrow(int pid)                           /* guest: ask the host for its car */
{
    BYTE *c; char m[128]; float a[3];
    if (*V.mode != 4) { aprint("borrow: guest only - the host can use its cars already"); return; }
    if (pid <= 0) {                                       /* the nearest host car within 15 m */
        BYTE *me = local_player(); float mp[3], bd = 1500.0f * 1500.0f; int p; pid = 0;
        if (!me) return; abs_pos(me, mp);
        for (p = 1; p <= 0xC00; p++) {
            BYTE *e = g_cl_ent ? (BYTE *)g_cl_ent[p] : NULL; float d;
            if (!e || V.sv_ent[p] || IsBadReadPtr(e, 0x940) || !is_vehicle_type(*(DWORD *)(e + 8))) continue;
            abs_pos(e, a); d = (a[0] - mp[0]) * (a[0] - mp[0]) + (a[2] - mp[2]) * (a[2] - mp[2]);
            if (d < bd) { bd = d; pid = p; }
        }
        if (!pid) { aprint("borrow: no host car within 15 m"); return; }
    }
    c = (BYTE *)g_cl_ent[pid];
    if (!c || IsBadReadPtr(c, 0x940)) { aprint("borrow: %d is not a host car here", pid); return; }
    if (!car_model(c, m)) m[0] = 0;
    abs_pos(c, a);
    carx_send(0, 1, pid, *(DWORD *)(c + 8), m, a, (float *)(c + 0x2C));
    g_carx_pend = pid; g_carx_t = GetTickCount();
    aprint("borrow: asked the host for car %d...", pid);
}
static void car_return(void)                              /* guest: give my (borrowed / own) car to the host */
{
    BYTE *e; char m[128]; float a[3];
    if (*V.mode != 4) { aprint("return: guest only"); return; }
    if (!g_mycar || !own_vehicle(g_mycar)) { aprint("return: you have no car of your own here"); return; }
    e = (BYTE *)V.sv_ent[g_mycar];
    { BYTE *me = local_player(); if (me && *(short *)(me + 0x101CE) == g_mycar) { aprint("return: get out of the car first"); return; } }
    if (!car_model(e, m)) { aprint("return: unknown car model"); return; }
    abs_pos(e, a);
    carx_send(0, 3, g_mycar, *(DWORD *)(e + 8), m, a, (float *)(e + 0x2C));
    aprint("return: handing car %d to the host...", g_mycar);
}
static void carx_rx(int host, BYTE *b, int n)
{
    struct ext_carx *m = (struct ext_carx *)b; int i, p; static int logs;
    if (n < (int)sizeof *m) return;
    m->model[127] = 0;
    if (host && m->op == 1) {                              /* guest takes our car */
        BYTE *e = (m->pid > 0 && m->pid < 4096) ? (BYTE *)V.sv_ent[m->pid] : NULL, *me = local_player();
        if (!e || IsBadReadPtr(e, 0x940) || !is_vehicle_type(*(DWORD *)(e + 8))) { carx_send(1, 9, m->pid, 0, "that car is gone", NULL, NULL); return; }
        if (me && *(short *)(me + 0x101CE) == m->pid) { carx_send(1, 9, m->pid, 0, "the host is driving it", NULL, NULL); return; }
        abs_pos(e, m->pos); memcpy(m->ang, e + 0x2C, 12);
        if (g_enremove) g_enremove(e);
        carx_send(1, 2, m->pid, m->type, m->model, m->pos, m->ang);
        logf("host: car %d '%s' handed to the guest", m->pid, m->model);
    } else if (!host && m->op == 2) {                      /* the host gave it: make ours */
        spawn_from_world();
        i = tmpl_find(is_vehicle_type(m->type) ? m->type : 0, m->model);
        if (i < 0) i = tmpl_find(0, m->model);
        p = i >= 0 ? spawn_make(i, m->pos, m->ang[1]) : 0;
        g_carx_pend = 0;
        if (p) { g_mycar = p; aprint("borrow: the car is yours now - press Use on it to get in"); logf("guest: host car %d is now my car %d", m->pid, p); }
        else { aprint("borrow: could not make that car here (no template for %s) - giving it back", m->model); carx_send(0, 3, 0, m->type, m->model, m->pos, m->ang); }
    } else if (host && m->op == 3) {                       /* guest gives a car back: make it here */
        spawn_from_world();
        i = tmpl_find(is_vehicle_type(m->type) ? m->type : 0, m->model);
        if (i < 0) i = tmpl_find(0, m->model);
        p = i >= 0 ? spawn_make(i, m->pos, m->ang[1]) : 0;
        carx_send(1, p ? 4 : 9, m->pid, m->type, p ? m->model : "the host has no template for that car", m->pos, m->ang);
        logf("host: guest returned car '%s' -> pid %d", m->model, p);
    } else if (!host && m->op == 4) {                      /* the host has it: remove ours */
        if (m->pid > 0 && own_vehicle(m->pid)) { if (g_enremove) g_enremove((BYTE *)V.sv_ent[m->pid]); if (g_mycar == m->pid) g_mycar = 0; }
        aprint("return: the host has the car now");
    } else if (!host && m->op == 9) {
        g_carx_pend = 0; aprint("car: %s", m->model);
    }
    if (logs++ < 40) logf("car hand-over: op %d pid %d '%s'", m->op, m->pid, m->model);
}

/* ==== 0.16.19: cars through the engine's own vehicle code =================================================
 * What the game already does (game.dll, read from the code):
 *  - "use car" on a client: VehicleUse (+0xCD8C0) sends msg 0x99 {0, player, car, cmd, flag} to the server;
 *    the server's msgVehicleUse calls car->UseCommand(machine, player, cmd, flag) (vtable +0x100). cmd 2 = get
 *    in: the car stores its driver (+0xC60), joins the player's side, goes on the player's car list
 *    (VehicleStackAdd, so it is saved) and tells the player's machine "attached" (0x99 sub 1). cmd 7 = get out:
 *    the car finds a free spot beside it, clears the driver and sends "detached" (0x99 sub 2 + the spot).
 *  - "attached" makes the player run svGetInCar -> StateGetInCar, which points the client's focus 0/1/4 at the
 *    car. "detached" runs svGetOutCar(spot) and points the focus back at the player.
 *  - driving: the client's copy of the car (cl_ent) collects the keys every frame (t_car::clRcvMsg 3: steer
 *    +0xB50, throttle +0xB54, key flags +0xB58, key events +0xB5C/+0xB60, mouse steer +0x11D8); the server's
 *    t_car::StateManual copies that block (0x110 bytes) from cl_ent into the server car and clears it. The
 *    car's movement then reaches every client through the normal entity updates (t_car::writemsg/readmsg).
 * The only part that never worked over the network is that last hand-over: the server reads the keys from
 * ITS OWN client copy of the car, so a guest's keys never reached the host.
 * Now: the guest's use of a host car goes to the host (K_NCAR), which calls the car's own UseCommand with the
 * guest's player; the guest's keys go to the host every frame (K_CARIN) and are put into the host's client
 * copy of that car, where StateManual picks them up. The car stays the host's car - one car for everyone. */
#define K_NCAR 24
#define K_CARIN 25
#pragma pack(push, 1)
struct ext_ncar { struct ext_hdr h; int op, car, pid; float o[3]; char txt[64]; };   /* 2 in, 7 out | 12 ok in, 17 ok out, 9 error */
struct ext_carin { struct ext_hdr h; int car; DWORD flags; float steer, thr, mouse; int nq; BYTE q[32]; };
#pragma pack(pop)
typedef void (__fastcall *fn_usecmd)(void *self, void *edx, int mid, int pid, int cmd, int flag);
typedef void (__fastcall *fn_svrcv)(void *self, void *edx, int msg, void *a, void *b);
typedef void (__fastcall *fn_this)(void *self, void *edx);
static int g_ncar_on = -1, g_drive_car, g_ncar_pend_car, g_ncar_pend_op, g_ncar_tries; static DWORD g_ncar_pend_t;
static BYTE *g_sgic_tramp; static DWORD g_testkeys_until;
static int jmp_patch(BYTE *at, const BYTE *expect, int n, void *to, BYTE **tramp);
static int ncar_on(void) { if (g_ncar_on < 0) g_ncar_on = GetPrivateProfileIntA("coop", "share_cars", 1, g_ini); return g_ncar_on; }
static int is_host_car(int c)
{
    BYTE *e;
    if (c <= 0 || c > 0xC00 || !g_cl_ent || V.sv_ent[c]) return 0;
    e = (BYTE *)g_cl_ent[c];
    return e && !IsBadReadPtr(e, 0x1200) && is_vehicle_type(*(DWORD *)(e + 8));
}
static void ncar_send(int host, int op, int car, int pid, const float *o, const char *txt)
{
    struct ext_ncar m;
    memset(&m, 0, sizeof m); m.h.magic = SYNC_MAGIC; m.h.kind = K_NCAR; m.h.seq = GetTickCount();
    m.op = op; m.car = car; m.pid = pid; if (o) memcpy(m.o, o, sizeof m.o); if (txt) strncpy(m.txt, txt, sizeof m.txt - 1);
    sync_send(host, &m, sizeof m);
}
static void ncar_request(int car, int cmd)          /* guest */
{
    char nm[64];
    if (!car_model((BYTE *)g_cl_ent[car], nm)) strcpy(nm, "car");
    g_ncar_pend_car = car; g_ncar_pend_op = cmd; g_ncar_pend_t = GetTickCount(); g_ncar_tries = 1;
    ncar_send(0, cmd, car, V.clfocus(10), NULL, NULL);
    logf("guest: asked the host to %s its car %d '%s'", cmd == 2 ? "let me drive" : "let me out of", car, nm);
}
/* guest: StateGetInCar reads the car from sv_ent (its yaw, +0x30); a host car is only in cl_ent here. */
static void __fastcall my_sgic(BYTE *self, void *edx)
{
    int c = *(short *)(self + 0x101CE), lent = 0;
    if (*V.mode == 4 && c > 0 && c < 4096 && !V.sv_ent[c] && g_cl_ent && g_cl_ent[c]) { V.sv_ent[c] = g_cl_ent[c]; lent = 1; }
    ((fn_this)g_sgic_tramp)(self, edx);
    if (lent && V.sv_ent[c] == g_cl_ent[c]) V.sv_ent[c] = NULL;
}
static BYTE *host_guest_for_car(BYTE *car, int *pid)
{
    int p, best = 0; float bd = 1e30f, a[3], b[3];
    abs_pos(car, a);
    for (p = 1; p < 4096; p++) {
        BYTE *e = (BYTE *)V.sv_ent[p]; float d;
        if (!is_guest_player(e)) continue;
        abs_pos(e, b); d = (a[0] - b[0]) * (a[0] - b[0]) + (a[2] - b[2]) * (a[2] - b[2]);
        if (d < bd) { bd = d; best = p; }
    }
    *pid = best;
    return best ? (BYTE *)V.sv_ent[best] : NULL;
}
static void host_ncar_rx(BYTE *b, int n)
{
    struct ext_ncar *m = (struct ext_ncar *)b; BYTE *c, *pe; int pid = 0, mid, drv; char nm[64]; float o[3];
    if (n < (int)sizeof *m || m->car <= 0 || m->car >= 4096) return;
    c = (BYTE *)V.sv_ent[m->car];
    if (!c || IsBadReadPtr(c, 0x1200) || !is_vehicle_type(*(DWORD *)(c + 8)) || !(*(DWORD *)(c + 0x38) & 0x100000)) {
        ncar_send(1, 9, m->car, 0, NULL, "that is not a car the host can lend"); return; }
    if (!car_model(c, nm)) strcpy(nm, "car");
    pe = host_guest_for_car(c, &pid);
    if (!pe) { ncar_send(1, 9, m->car, 0, NULL, "the host has no copy of your player"); return; }
    mid = *(int *)(pe + 0x1A4); drv = *(short *)(c + 0xC60);
    if (m->op == 2) {
        if (drv && drv != pid) { ncar_send(1, 9, m->car, pid, NULL, "someone is driving that car"); return; }
        if (drv != pid) car_unlock(c);                         /* shared: the guest may drive any host car */
        if (drv != pid) __try { ((fn_usecmd)(*(BYTE ***)c)[0x100 / 4])(c, NULL, mid, pid, 2, 0); } __except (EXCEPTION_EXECUTE_HANDLER) { logf("host: UseCommand(get in) faulted"); }
        if (*(short *)(c + 0xC60) == pid) {
            logf("host: guest player %d (machine %d) drives my car %d '%s' (the car's own UseCommand)", pid, mid, m->car, nm);
            ncar_send(1, 12, m->car, pid, NULL, nm);
        } else ncar_send(1, 9, m->car, pid, NULL, "the game said no (locked car? needs its key?)");
    } else if (m->op == 7) {
        if (drv == pid) __try { ((fn_usecmd)(*(BYTE ***)c)[0x100 / 4])(c, NULL, mid, pid, 7, 0); } __except (EXCEPTION_EXECUTE_HANDLER) { logf("host: UseCommand(get out) faulted"); }
        if (*(short *)(c + 0xC60) == pid) { ncar_send(1, 9, m->car, pid, NULL, "slow down to get out"); return; }
        {   float yaw = ((float *)(c + 0x2C))[1];
            abs_pos(c, o); o[0] += 260.0f * (float)cos(yaw); o[2] -= 260.0f * (float)sin(yaw); o[1] += 80.0f; }
        logf("host: guest player %d got out of my car %d '%s'", pid, m->car, nm);
        ncar_send(1, 17, m->car, pid, o, nm);
    }
}
static void guest_ncar_rx(BYTE *b, int n)
{
    struct ext_ncar *m = (struct ext_ncar *)b; int me = V.clfocus(10); BYTE *pe = (me > 0 && me < 4096) ? (BYTE *)V.sv_ent[me] : NULL;
    if (n < (int)sizeof *m) return;
    m->txt[sizeof m->txt - 1] = 0;
    if (m->car == g_ncar_pend_car) g_ncar_pend_car = 0;
    if (m->op == 9) { logf("guest: host car %d: %s", m->car, m->txt); aprint("car: %s", m->txt); return; }
    if (!pe || !is_play(pe)) { logf("guest: car answer but no local player"); return; }
    if (m->pid != me) logf("guest: note - the host knows my player as %d, here it is %d", m->pid, me);
    if (m->op == 12) {
        if (*(short *)(pe + 0x101CE) != m->car)
            __try { ((fn_svrcv)(*(BYTE ***)pe)[0x20 / 4])(pe, NULL, 0xFA0, (void *)(INT_PTR)m->car, NULL); } __except (EXCEPTION_EXECUTE_HANDLER) { logf("guest: get-in faulted"); }
        g_drive_car = m->car;
        logf("guest: I drive the host's car %d '%s' (in: %d)", m->car, m->txt, *(short *)(pe + 0x101CE));
        aprint("you drive the host's %s - it is the same car on both PCs", m->txt);
    } else if (m->op == 17) {
        float w[3]; int k;
        for (k = 0; k < 3; k++) w[k] = m->o[k] - (g_worigin ? g_worigin[k] : 0);
        if (*(short *)(pe + 0x101CE) == m->car)
            __try { ((fn_svrcv)(*(BYTE ***)pe)[0x20 / 4])(pe, NULL, 0xFA1, w, NULL); } __except (EXCEPTION_EXECUTE_HANDLER) { logf("guest: get-out faulted"); }
        g_drive_car = 0;
        logf("guest: out of the host's car %d (in: %d)", m->car, *(short *)(pe + 0x101CE));
    }
}
static struct { int car; DWORD t, flags; float steer, thr, mouse; int nq; BYTE q[32]; } g_cin[8];
static void host_carin_rx(BYTE *b, int n)
{
    struct ext_carin *m = (struct ext_carin *)b; int i, k, f = -1;
    if (n < (int)sizeof *m || m->car <= 0 || m->car >= 4096 || m->nq < 0 || m->nq > 32) return;
    for (i = 0; i < 8; i++) if (g_cin[i].car == m->car) { f = i; break; }
    if (f < 0) for (i = 0; i < 8; i++) if (!g_cin[i].car || GetTickCount() - g_cin[i].t > 5000) { f = i; g_cin[i].car = m->car; g_cin[i].nq = 0; break; }
    if (f < 0) return;
    g_cin[f].t = GetTickCount(); g_cin[f].flags = m->flags; g_cin[f].steer = m->steer; g_cin[f].thr = m->thr; g_cin[f].mouse = m->mouse;
    for (k = 0; k < m->nq && g_cin[f].nq < 32; k++) g_cin[f].q[g_cin[f].nq++] = m->q[k];
}
static void host_carin_tick(void)
{
    static int logs; int i, k; DWORD now = GetTickCount();
    for (i = 0; i < 8; i++) {
        BYTE *c, *cl; int drv, q;
        if (!g_cin[i].car || now - g_cin[i].t > 300) continue;
        c = (BYTE *)V.sv_ent[g_cin[i].car]; cl = g_cl_ent ? (BYTE *)g_cl_ent[g_cin[i].car] : NULL;
        if (!c || !cl || IsBadWritePtr(cl, 0x1200)) continue;
        drv = *(short *)(c + 0xC60);
        if (drv <= 0 || drv >= 4096 || !is_guest_player((BYTE *)V.sv_ent[drv])) continue;
        *(float *)(cl + 0xB50) = g_cin[i].steer; *(float *)(cl + 0xB54) = g_cin[i].thr;
        *(DWORD *)(cl + 0xB58) |= g_cin[i].flags; *(float *)(cl + 0x11D8) = g_cin[i].mouse;
        q = *(int *)(cl + 0xB5C);
        for (k = 0; k < g_cin[i].nq && q >= 0 && q < 0xF0; k++) cl[0xB60 + q++] = g_cin[i].q[k];
        *(int *)(cl + 0xB5C) = q; g_cin[i].nq = 0;
        if (logs < 6 && (g_cin[i].steer != 0 || g_cin[i].thr != 0)) { logs++; logf("host: guest's keys into car %d: steer %.2f throttle %.2f flags %X", g_cin[i].car, g_cin[i].steer, g_cin[i].thr, g_cin[i].flags); }
    }
}
static void guest_drive_tick(void)
{
    static float as, at; static DWORD af, last; static int frames, nq, logs; static BYTE q[32];
    BYTE *me, *cl, *rb; int c, k, n; DWORD now = GetTickCount();
    if (!ncar_on()) return;
    if (g_ncar_pend_car && now - g_ncar_pend_t > 1500) {
        if (g_ncar_tries++ < 3) { g_ncar_pend_t = now; ncar_send(0, g_ncar_pend_op, g_ncar_pend_car, V.clfocus(10), NULL, NULL); }
        else { logf("guest: the host did not answer about car %d", g_ncar_pend_car); aprint("car: the host did not answer"); g_ncar_pend_car = 0; }
    }
    me = local_player(); if (!me) return;
    c = *(short *)(me + 0x101CE);
    if (!is_host_car(c)) { g_drive_car = 0; return; }
    g_drive_car = c; cl = (BYTE *)g_cl_ent[c];
    if (g_testkeys_until && (int)(g_testkeys_until - now) > 0) *(float *)(cl + 0xB54) += 1.0f;   /* TEST: throttle */
    as += *(float *)(cl + 0xB50); at += *(float *)(cl + 0xB54); af |= *(DWORD *)(cl + 0xB58) & ~4u;
    n = *(int *)(cl + 0xB5C);
    for (k = 0; k < n && k < 0xF0 && nq < 32; k++) q[nq++] = cl[0xB60 + k];
    memset(cl + 0xB50, 0, 0x110);
    frames++;
    memcpy(me + 0x20, cl + 0x20, 12);                       /* the driver rides along (and the host's copy with it) */
    rb = *(BYTE **)(me + 0x928); if (rb && !IsBadWritePtr(rb + 0xFC, 12)) memcpy(rb + 0xFC, cl + 0x20, 12);
    if (now - last >= 15 && frames) {
        struct ext_carin m;
        memset(&m, 0, sizeof m); m.h.magic = SYNC_MAGIC; m.h.kind = K_CARIN; m.h.seq = now;
        m.car = c; m.flags = af; m.steer = as / frames; m.thr = at / frames; m.mouse = *(float *)(cl + 0x11D8); m.nq = nq; memcpy(m.q, q, nq);
        sync_send(0, &m, sizeof m);
        if (logs < 6 && (m.steer != 0 || m.thr != 0)) { logs++; logf("guest: my keys for host car %d: steer %.2f throttle %.2f", c, m.steer, m.thr); }
        last = now; as = at = 0; af = 0; frames = 0; nq = 0;
    }
}

static void ncar_cmd(const char *what, const char *arg)    /* admin: drive [TEXT|PID] | getout | testkeys SECS */
{
    BYTE *me = local_player(); float mp[3]; int p, best = 0; float bd = 1e30f; char m[64], key[64];
    if (*V.mode != 4) { aprint("%s: only on the guest (the host just gets in)", what); return; }
    if (!ncar_on()) { aprint("%s: share_cars=0", what); return; }
    if (!strcmp(what, "getout")) { if (g_drive_car) ncar_request(g_drive_car, 7); else aprint("getout: not in a host car"); return; }
    if (!strcmp(what, "testkeys")) { int secs = atoi(arg) > 0 ? atoi(arg) : 3; g_testkeys_until = GetTickCount() + secs * 1000; aprint("testkeys: throttle held for %d s (TEST)", secs); return; }
    if (!me) { aprint("drive: no local player"); return; }
    abs_pos(me, mp); strncpy(key, arg, 63); key[63] = 0; _strlwr(key);
    if (atoi(arg) > 0) best = atoi(arg);
    else for (p = 1; p <= 0xC00; p++) {
        float a[3], d;
        if (!is_host_car(p)) continue;
        if (key[0]) { if (!car_model((BYTE *)g_cl_ent[p], m)) continue; _strlwr(m); if (!strstr(m, key)) continue; }
        abs_pos((BYTE *)g_cl_ent[p], a); d = (a[0] - mp[0]) * (a[0] - mp[0]) + (a[2] - mp[2]) * (a[2] - mp[2]);
        if (d < bd) { bd = d; best = p; }
    }
    if (!is_host_car(best)) { aprint("drive: no host car found"); return; }
    ncar_request(best, 2);
}
static void install_ncar_guest(BYTE *g)
{
    static const BYTE want[] = { 0x83, 0xEC, 0x0C, 0x56, 0x8B, 0xF1 };
    if (!ncar_on()) { logf("0.16.19: shared cars off (share_cars=0)"); return; }
    logf("0.16.19: host cars are driven through the game's own vehicle code%s",
         jmp_patch(g + 0x753D0, want, sizeof want, (void *)my_sgic, &g_sgic_tramp) ? "" : " - StateGetInCar bytes differ, NOT installed");
    if (!g_sgic_tramp) g_ncar_on = 0;
}

static void __cdecl my_taxi(DWORD smid)
{
    int m = *V.mode;
    logf("guest: taxi to map part %lu (run as single player for the trip)", smid);
    if (m == 4) *V.mode = 1;
    ((void (__cdecl *)(DWORD))g_taxi_fn)(smid);
    *V.mode = m;
    logf("guest: taxi trip done");
}
static void install_taxi(BYTE *g)
{
    BYTE *j = g + 0x73B51; DWORD old; int taxi = GetPrivateProfileIntA("coop", "client_use_taxi", 1, g_ini);
    if (!taxi && !GetPrivateProfileIntA("coop", "client_interact", 1, g_ini)) return;
    if (g[0xDEE0] == 0x83 && g[0xDEE1] == 0xEC && g[0xDEE2] == 0x38) g_opentaxi = (fn_v15)(g + 0xDEE0);
    if (j[0] == 0x0F && j[1] == 0x84 && j + 6 + *(int *)(j + 2) == g + 0x74075 && g_opentaxi) {
        g_sm_exit = g + 0x74075;
        VirtualProtect(j + 2, 4, PAGE_EXECUTE_READWRITE, &old);
        *(int *)(j + 2) = (int)((BYTE *)sm_nosv_stub - (j + 6));
        VirtualProtect(j + 2, 4, old, &old);
    } else logf("guest: StateManual bytes differ, taxi stand not hooked");
    if (taxi && g[0xC87A0] == 0x81 && g[0xC87A1] == 0xEC) {
        g_taxi_fn = g + 0xC87A0;
        if (!patch_call(g + 0x15334, g_taxi_fn, (void *)my_taxi)) { g_taxi_fn = NULL; logf("guest: taxi call site differs"); }
    }
    logf("guest: taxi support %s / %s", g_sm_exit ? "stand on" : "stand off", g_taxi_fn ? "trip on" : "trip off");
}

static int jmp_patch(BYTE *at, const BYTE *expect, int n, void *to, BYTE **tramp)
{
    DWORD old; BYTE *t;
    if (memcmp(at, expect, n)) return 0;
    if (tramp) {
        t = (BYTE *)VirtualAlloc(NULL, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        memcpy(t, at, n); t[n] = 0xE9; *(int *)(t + n + 1) = (int)((at + n) - (t + n + 5));
        *tramp = t;
    }
    VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &old);
    at[0] = 0xE9; *(int *)(at + 1) = (int)((BYTE *)to - (at + 5));
    VirtualProtect(at, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 5);
    return 1;
}

/* ---- 0.14.1 bullets: the bullet manager keeps a list of pids it can hit (game +0x7F56A4, bmEntityCreated
 * +0xA62B0), filled when SERVER entities are created, and every frame bmNewFrame takes each entry's position
 * from sv_ent (and drops the entry if sv_ent is empty). On the guest the host's NPCs exist only in cl_ent, so
 * they were never in the list and bullets went through them. Guest: those lookups read cl_ent, and the
 * host's NPCs/animals/vehicles are registered. */
typedef void (__cdecl *fn_bmcreated)(void *e);
static fn_bmcreated g_bmcreated;
static void *g_bmreg[4096];
static int g_bm_players;

static int patch_svent_read(BYTE *at, void **sv, void **cl)
{
    DWORD old; BYTE *imm;
    if (at[0] == 0xA1) imm = at + 1;
    else if (at[0] == 0x8B && (at[1] & 0xC7) == 0x05) imm = at + 2;
    else return 0;
    if (*(void ***)imm != sv) return 0;
    VirtualProtect(imm, 4, PAGE_EXECUTE_READWRITE, &old); *(void ***)imm = cl; VirtualProtect(imm, 4, old, &old);
    return 1;
}

static void guest_bm_register(void)
{
    static DWORD last; static int logged; DWORD now = GetTickCount(); int p, n = 0;
    if (!g_bmcreated || now - last < 1000) return;
    last = now;
    for (p = 1; p <= 0xC00; p++) {
        BYTE *c = (BYTE *)g_cl_ent[p]; DWORD t;
        if (!c || V.sv_ent[p]) { g_bmreg[p] = NULL; continue; }
        if (g_bmreg[p] == c || IsBadReadPtr(c, 0x2c)) continue;
        t = *(DWORD *)(c + 8);
        if (t == 'play' && !g_bm_players) continue;
        if (t != 'play' && t != 'mhtm' && t != 'ecar' && t != 'bird' && t != 'mdog' && t != 'fish' && t != 'mjgr' && t != 'esnk' && t != 'enpc') continue;
        g_bmcreated(c);
        g_bmreg[p] = c; n++;
    }
    if (n && logged++ < 10) logf("guest: %d host NPCs/animals/vehicles can now be hit by our bullets", n);
}

/* ---- 0.14.2: t_player::SetInfocusPID (the "what am I looking at" code, +0x6E28C and +0x6E2E3) uses the same
 * bullet trace, got the host's NPCs/corpses from it and read them from sv_ent (empty on the guest): crash at
 * SetInfocusPID+0x509 when walking up to a corpse. There the trace now ignores host-only entities. */
typedef int (__cdecl *fn_trace)(int pid, void *a, void *b, DWORD d);
static fn_trace o_trace;
/* ---- 0.16 guest "proxy": the host's NPCs, corpses and items exist on the guest only in cl_ent, and the
 * look-at code (SetInfocusPID), the HUD prompt (gamecodeNewFrame: cur_highlight_pid -> msg 0x76 with the
 * object's name and action) and the quick menus read sv_ent. While those run, the host object the guest
 * looks at is put into sv_ent[pid] (the same object the guest draws) and taken out right after, so the
 * guest's own server loops never see it. Every reader of those slots outside the window null-checks. */
static int g_px_pid[8], g_npx; static void *g_px_ent[8];
static void proxy_on(int pid)
{
    void *c;
    if (g_npx >= 8 || pid <= 0 || pid >= 4096 || !g_cl_ent || V.sv_ent[pid]) return;
    c = (void *)g_cl_ent[pid];
    if (!c || IsBadReadPtr(c, 0x940)) return;
    V.sv_ent[pid] = c; g_px_pid[g_npx] = pid; g_px_ent[g_npx] = c; g_npx++;
}
static void __cdecl proxy_off(void)
{
    while (g_npx > 0) { g_npx--; if (V.sv_ent[g_px_pid[g_npx]] == g_px_ent[g_npx]) V.sv_ent[g_px_pid[g_npx]] = NULL; }
}
static int __cdecl my_trace(int pid, void *a, void *b, DWORD d)
{
    int r = (short)o_trace(pid, a, b, d);
    if (*V.mode == 4 && r > 0 && r < 4096 && !V.sv_ent[r]) {
        if (g_interact_on) { proxy_on(r); if (V.sv_ent[r]) g_trace_pid = r; return V.sv_ent[r] ? r : 0; }   /* the SetInfocusPID wrapper clears it */
        return 0;
    }
    return r;
}

static int patch_call_keep(BYTE *at, void *to, void **orig)
{
    BYTE *t;
    if (at[0] != 0xE8) return 0;
    t = at + 5 + *(int *)(at + 1);
    if (*orig && *orig != t) return 0;
    *orig = t;
    return patch_call(at, t, to);
}

/* ---- 0.14.2: the guest never runs gtimeNewFrame (+0xAFF00), which hands the clock to Xenus (pipeline 0x80D2)
 * and sets the daylight level, so the guest's sky stayed at its start hour (14:00) while the game clock was
 * the host's. The guest now runs it every frame. ---- */
typedef void (__cdecl *fn_v)(void);
static fn_v g_gtime_frame;

/* ---- 0.14.1 host: does the game accept a guest's door click? (ParseReliable +0x198FB -> scenaryClickOnDoor) */
static fn_cdoor g_cdoor_host;
static int __cdecl host_cdoor(int id)
{
    static int logged; int r = g_cdoor_host(id);
    if (logged++ < 20) logf("host: door click (door id %d) %s", (short)id, r ? "accepted, the door opens" : "REFUSED by the game (locked or story door?)");
    return r;
}

/* ---- 0.14.1 both: the time/sky values Xenus really uses, every 30 s, to compare host and guest ---- */
static void time_log(BYTE *g)
{
    static DWORD last; DWORD now = GetTickCount(); BYTE *x = (BYTE *)GetModuleHandleA(NULL);
    if (now - last < 30000) return;
    last = now;
    logf("time: game seconds %.0f | Xenus AA=%u AC=%u AE=%u | sky %lu next %lu rain %u | light %.2f",
         *(float *)(g + GT_ELAPSED) * 10 + *(float *)(g + GT_START),
         *(WORD *)(x + 0x25941AA), *(WORD *)(x + 0x25941AC), *(WORD *)(x + 0x25941AE),
         *(DWORD *)(x + 0x25941B4), *(DWORD *)(x + 0x25941B8), x[0x25941CC], *(float *)(g + 0x116CDC));
}

static void install_014(BYTE *g, int host)
{
    static const BYTE gpr[] = { 0x8B, 0x44, 0x24, 0x0C, 0x8B, 0x4C, 0x24, 0x04 };
    static const BYTE vu[] = { 0x83, 0xEC, 0x50, 0x56, 0x8D, 0x44, 0x24, 0x14 };
    g_parse_rel = g + 0x18810;
    logf("0.14: message log %s", jmp_patch(g + 0x15000, gpr, sizeof gpr, (void *)my_gpr, NULL) ? "on" : "NOT installed (bytes differ)");
    g_respawn_on = GetPrivateProfileIntA("coop", "respawn", 1, g_ini);
    if (host) {
        g_cdoor_host = (fn_cdoor)(g + 0xC3EF0);
        if (g[0xC3EF0] == 0x66) logf("host: door click log %s", patch_call(g + 0x198FB, g + 0xC3EF0, (void *)host_cdoor) ? "on" : "not installed");
        o_bmshot = (fn_bmshot)(g + 0xA5430);
        logf("host: guest hits %s", patch_call(g + 0x18F4D, g + 0xA5430, (void *)my_bmshot) ? "logged, guest player counts as a player" : "hook not installed");
        {   char tv[32]; int second = patch_call(g + 0x3C98B, g + 0xA5430, (void *)my_bmshot);
            GetPrivateProfileStringA("coop", "enemy_toughness", "0", tv, sizeof tv, g_ini); g_tough_ini = (float)atof(tv);
            logf("0.16.13: enemy toughness %s (second hit path %s)", g_tough_ini > 0 ? tv : "auto: 1 + 0.5 per extra player", second ? "hooked" : "not hooked");
        }
        return;
    }
    if (GetPrivateProfileIntA("coop", "client_shoot_host_npcs", 1, g_ini)) {
        void **sv = find_iat((HMODULE)g, "vital.dll", "?sv_ent@@3PAPAVt_entity@@A");
        void **cl = find_iat((HMODULE)g, "vital.dll", "?cl_ent@@3PAPAVt_entity@@A");
        BYTE *a = g + 0xA47DB, *b = g + 0xA6191; DWORD old; int ok = 0;
        g_shotobj = g + 0xA61D0;
        if (sv && cl && a[0] == 0x8B && a[1] == 0x0D && *(void ***)(a + 2) == sv && b[0] == 0x8B && b[1] == 0x15 && *(void ***)(b + 2) == sv) {
            VirtualProtect(a, 6, PAGE_EXECUTE_READWRITE, &old); *(void ***)(a + 2) = cl; VirtualProtect(a, 6, old, &old);
            VirtualProtect(b, 6, PAGE_EXECUTE_READWRITE, &old); *(void ***)(b + 2) = cl; VirtualProtect(b, 6, old, &old);
            ok = patch_call(g + 0x1E495, g_shotobj, (void *)my_shotobj) + patch_call(g + 0xA47F8, g_shotobj, (void *)my_shotobj)
               + patch_call(g + 0xA61A7, g_shotobj, (void *)my_shotobj);
        }
        logf("guest: bullet hits on the host's NPCs are reported to the host (%d of 3 call sites)", ok);
        if (sv && cl && ok) {
            static const DWORD sites[] = { 0xA4E5D, 0xA5FDC, 0xA60C8, 0xA686E };
            int i, n = 0;
            for (i = 0; i < 4; i++) n += patch_svent_read(g + sites[i], sv, cl);
            g_bmcreated = (fn_bmcreated)(g + 0xA62B0);
            g_bm_players = GetPrivateProfileIntA("coop", "friendly_fire", 0, g_ini);
            logf("guest: bullet traces use the host's entities (%d of 4 lookups patched)", n);
            n = patch_call_keep(g + 0x6E28C, (void *)my_trace, (void **)&o_trace) + patch_call_keep(g + 0x6E2E3, (void *)my_trace, (void **)&o_trace);
            logf("guest: look-at trace guarded (%d of 2)", n);
            if (n != 2) { g_bmcreated = NULL; logf("guest: look-at guard missing, host NPCs NOT made hittable (would crash)"); }
        }
    }
    if (GetPrivateProfileIntA("coop", "client_use_vehicles", 1, g_ini))
        logf("guest: own vehicles usable %s", jmp_patch(g + 0xCD8C0, vu, sizeof vu, (void *)my_vehuse, &g_vehuse_tramp) ? "(VehicleUse hooked)" : "- NOT installed (bytes differ)");
    install_ncar_guest(g);
}

/* 0.15.1: which actors are NOT shared. Every 30 s (10 times): per type, how many this machine runs itself
 * (sv), with and without the "networked" bit (+0x39 & 0x80 - without it the host never sends them), and how
 * many it only has as the other side's copy (cl-only). */
static void npc_census(int host)
{
    static DWORD last; static int runs; DWORD now = GetTickCount();
    DWORD ty[48]; int own[48], ownloc[48], remote[48], n = 0, p, k; char line[1500], nm[5]; int o = 0;
    if (runs >= 10 || now - last < 30000) return;
    last = now; runs++;
    for (p = 1; p < 4096; p++) {
        BYTE *sv = (BYTE *)V.sv_ent[p], *cl = (BYTE *)g_cl_ent[p], *e = sv ? sv : cl; DWORD t;
        if (!e || IsBadReadPtr(e, 0x40)) continue;
        t = *(DWORD *)(e + 8);
        if (!dedupe_type(t) && t != 0x706C6179) continue;
        for (k = 0; k < n; k++) if (ty[k] == t) break;
        if (k == n) { if (n == 48) continue; ty[n] = t; own[n] = ownloc[n] = remote[n] = 0; n++; }
        if (sv) { if (sv[0x39] & 0x80) own[k]++; else ownloc[k]++; } else remote[k]++;
    }
    for (k = 0; k < n && o < (int)sizeof line - 40; k++) { tname(ty[k], nm); o += _snprintf(line + o, sizeof line - o - 1, " %s:%d/%d/%d", nm, own[k], ownloc[k], remote[k]); }
    line[o] = 0;
    logf("npcs: %s census (type: own networked / own not networked / other side's copy):%s", host ? "host" : "guest", line);
}

static void world_sync_tick(void)
{
    static DWORD ready_at; BYTE *g = (BYTE *)GetModuleHandleA("game.dll");
    int host = *V.mode == 3, ready;
    if (!g) return;
    if (g_sync_on < 0) {
        HMODULE v = GetModuleHandleA("vital.dll");
        BYTE *cw = (BYTE *)GetProcAddress((HMODULE)g, "?CreateWeapon@t_player@@QAEXXZ");
        g_sync_on = GetPrivateProfileIntA("coop", "sync_clock", 1, g_ini);
        g_sync_port = GetPrivateProfileIntA("coop", "sync_port", 15013, g_ini);
        g_dedupe_on = GetPrivateProfileIntA("coop", "client_remove_duplicates", 1, g_ini);
        g_dedupe_veh = GetPrivateProfileIntA("coop", "client_remove_duplicate_vehicles", 0, g_ini);
        g_sync_weather = GetPrivateProfileIntA("coop", "sync_weather", 1, g_ini);
        g_click_map = GetPrivateProfileIntA("coop", "client_use_doors", 1, g_ini);
        if (!host && g_click_map) {
            g_cdoor = (fn_cdoor)GetProcAddress((HMODULE)g, "?scenaryClickOnDoor@@YAHF@Z");
            g_cbtn = (fn_cbtn)GetProcAddress((HMODULE)g, "?scenaryClickOnButton@@YAHFF@Z");
            if (!g_cdoor && g[0xC3EF0] == 0x66) g_cdoor = (fn_cdoor)(g + 0xC3EF0);
            if (!g_cbtn && g[0xC3F20] == 0x83) g_cbtn = (fn_cbtn)(g + 0xC3F20);
            o_click = (fn_click)(g + 0x8700);
            if (patch_call(g + 0x73D98, g + 0x8700, (void *)my_click) && patch_call(g + 0x73DEF, g + 0x8700, (void *)my_click))
                logf("guest: doors/buttons open here and on the host (door %p button %p)", (void *)g_cdoor, (void *)g_cbtn);
            else logf("guest: click call sites differ, door sync not installed");
        }
        g_weapon_fix = GetPrivateProfileIntA("coop", "host_guest_weapon", 1, g_ini);
        g_enremove = (fn_enremove)GetProcAddress(v, "EN_RemoveFromScene");
        if (!g_enremove) g_enremove = (fn_enremove)GetProcAddress(v, "?EN_RemoveFromScene@@YAXPAVt_entity@@@Z");
        if (!cw) cw = g + 0x6C430;
        if (cw[0] == 0x53 && cw[1] == 0x55 && cw[2] == 0x56 && cw[3] == 0x57 && cw[4] == 0x8B && cw[5] == 0xF9) g_createweapon = (fn_this0)cw;
        logf("sync: clock=%d port=%d remove_duplicates=%d (vehicles %d) guest_weapon=%d | EN_RemoveFromScene %p CreateWeapon %p",
             g_sync_on, g_sync_port, g_dedupe_on, g_dedupe_veh, g_weapon_fix, (void *)g_enremove, (void *)g_createweapon);
        if (g_sync_on) sync_open(host);
        install_014(g, host);
        install_015(g, host);
        install_016(g, host);
        install_0161(g, host);
        install_0164(g, host);
        install_0166(g, host);
        install_0169(g, host);
        install_01612(g, host);
        install_01616(g, host);
        install_rewards(g);
        if (host) hook_game_msgout(g);
    }
    ready = host || *((BYTE *)GetModuleHandleA(NULL) + 0xDE3928);
    if (ready && !ready_at) ready_at = GetTickCount();
    if (g_sync_on > 0 && g_sync != INVALID_SOCKET) { if (host) sync_host_tick(g); else sync_guest_tick(g, ready); }
    if (!g_cl_ent) return;
    if (ready) weapon_check(host);
    if (host) respawn_tick(g);
    else if (ready && g_respawn_on) guest_death_tick();
    if (!host && ready && g_sync_on > 0) {
        if (!g_gtime_frame && g[0xAFF00] == 0x8B && g[0xAFF01] == 0x0D) { g_gtime_frame = (fn_v)(g + 0xAFF00); logf("guest: runs gtimeNewFrame (time of day to Xenus)"); }
        if (g_gtime_frame) g_gtime_frame();
    }
    if (ready) time_log(g);
    if (!host && ready) guest_bm_register();
    if (!host && ready && g_click_map && g_cdoor) guest_door_mirror();
    tick_015(g, host, ready);
    if (!host && ready) interact_tick();
    if (host && ready && g_sens_on) host_guest_ai_tick();
    if (host && ready && g_sync != INVALID_SOCKET) { host_dead_tick(); host_apos_tick(); host_vpos_tick(); host_restock_tick(); host_carin_tick(); }
    if (!host && ready && g_sync != INVALID_SOCKET) guest_misc_tick();
    if (host && ready && g_sync != INVALID_SOCKET) inv_host_tick();
    if (!host && ready && g_sync != INVALID_SOCKET) guest_have_tick();
    if (ready) npc_census(host);
    if (!host && ready) {
        static DWORD last; DWORD now = GetTickCount();
        if (now - last >= 2000) { last = now; guest_dedupe(now - ready_at); }
    }
}
/* ---- map streaming for every player. game.dll mapNewFrame (+0xB48E0) loads the map parts (static meshes)
 * in a 40000-unit box around clGetFocus(4) - the LOCAL player only - and unloads parts too far from it
 * (mapUnloadSMID, SM id in EAX, single call at +0xB4E12). A remote player outside that area stands in
 * unloaded geometry: the host crashed in clUpdateRoomLinkFor/GetPortalList, the guest stalled in the
 * renderer once the host's NPCs arrived. Fix: after the normal pass, run mapNewFrame again with the
 * focus pointed at each remote player, and never unload a part that is near ANY player. ---- */
#define MNF_FUNC  0xB48E0
#define MNF_CALL1 0x1364C
#define MNF_CALL2 0xB36FF
#define UNL_CALL  0xB4E12
#define UNL_FUNC  0xB7230
#define MAP_THROTTLE 0x7F5794   /* float: last time the pass ran (every 0.1 s) */
#define MAP_LASTPOS  0x28EFA8   /* float[3] (0.12.1 had 0x228EFA8 = outside game.dll -> host crash) */
#define MAP_LASTDIR  0x2927B8   /* float[3] */
#define MAP_MISSION  0x7F57A8   /* active mission SM id, written by the pass */
typedef int (__cdecl *fn_getfocus)(int);
typedef void (__cdecl *fn_wldbbox)(int, float *, float *);
static fn_void o_mapnewframe;
static DWORD o_unload;
static fn_getfocus o_clgetfocus;
static fn_wldbbox g_smbbox;
static float *g_worigin;
static int g_focus_override, g_pl_n, g_remote[3], g_remote_n, g_unload_vetoes;
static float g_pl_pos[4][3];

static int __cdecl my_clgetfocus(int slot)
{
    if (slot == 4 && g_focus_override) return g_focus_override;
    return o_clgetfocus(slot);
}

static void stream_players_update(void)
{
    /* local = any of our own focus pids (player, camera, vehicle): in a car clGetFocus(4) is the car, and
     * 0.12.1 then took the host's own player for a remote one */
    static const int fs[4] = { 10, 0, 1, 4 };
    int local[4], p, k, mine;
    g_pl_n = 0; g_remote_n = 0;
    if (!g_cl_ent || !o_clgetfocus) return;
    for (k = 0; k < 4; k++) local[k] = o_clgetfocus(fs[k]);
    for (p = 1; p < 4096 && g_pl_n < 4; p++) {
        BYTE *e = (BYTE *)g_cl_ent[p];
        if (!e || IsBadReadPtr(e, 0x2c) || !is_play(e)) continue;
        for (mine = 0, k = 0; k < 4; k++) if (local[k] == p) mine = 1;
        g_pl_pos[g_pl_n][0] = *(float *)(e + 0x20) + g_worigin[0];
        g_pl_pos[g_pl_n][1] = *(float *)(e + 0x24) + g_worigin[1];
        g_pl_pos[g_pl_n][2] = *(float *)(e + 0x28) + g_worigin[2];
        g_pl_n++;
        if (!mine && g_remote_n < 3) g_remote[g_remote_n++] = p;
    }
}

static void __cdecl map_frame_wrap(void)
{
    BYTE *g = (BYTE *)GetModuleHandleA("game.dll");
    int i; static int logged; static DWORD last_list, last_pass; DWORD now = GetTickCount();
    /* 0.14.5: the player scan (4096 entries) and the extra full streaming pass per remote player ran EVERY
     * frame (throttle forced to -1e9) - the guest's framerate drop. Now: list every 0.5 s, pass every 0.3 s. */
    if (now - last_list >= 500) { last_list = now; stream_players_update(); }
    o_mapnewframe();
    if (!g_remote_n || now - last_pass < 300) return;
    last_pass = now;
    {
        float thr = *(float *)(g + MAP_THROTTLE), pos[3], dir[3];
        DWORD mis = *(DWORD *)(g + MAP_MISSION);
        memcpy(pos, g + MAP_LASTPOS, 12); memcpy(dir, g + MAP_LASTDIR, 12);
        for (i = 0; i < g_remote_n; i++) {
            BYTE *e = (BYTE *)g_cl_ent[g_remote[i]];
            if (!e || IsBadReadPtr(e, 0x2c) || !is_play(e)) continue;
            *(float *)(g + MAP_THROTTLE) = -1e9f;   /* let the pass run now */
            g_focus_override = g_remote[i];
            o_mapnewframe();
            g_focus_override = 0;
            if (logged++ < 3) logf("streaming: also loading map parts around remote player pid %d", g_remote[i]);
        }
        *(float *)(g + MAP_THROTTLE) = thr;
        memcpy(g + MAP_LASTPOS, pos, 12); memcpy(g + MAP_LASTDIR, dir, 12);
        *(DWORD *)(g + MAP_MISSION) = mis;
        o_mapnewframe();   /* throttled, so this only puts the sky back for the local player */
        memcpy(g + MAP_LASTPOS, pos, 12); memcpy(g + MAP_LASTDIR, dir, 12);
    }
}

static int __cdecl unload_veto(int smid)
{
    float mn[3], mx[3], d, dx, dz; int i;
    if (g_pl_n < 2 || !g_smbbox) return 0;
    g_smbbox(smid, mn, mx);
    for (i = 0; i < g_pl_n; i++) {
        dx = g_pl_pos[i][0] < mn[0] ? mn[0] - g_pl_pos[i][0] : (g_pl_pos[i][0] > mx[0] ? g_pl_pos[i][0] - mx[0] : 0);
        dz = g_pl_pos[i][2] < mn[2] ? mn[2] - g_pl_pos[i][2] : (g_pl_pos[i][2] > mx[2] ? g_pl_pos[i][2] - mx[2] : 0);
        d = dx * dx + dz * dz;
        if (d < 40000.0f * 40000.0f) {
            if (g_unload_vetoes++ < 10) logf("streaming: kept map part %d loaded (player %d is near it)", smid, i);
            return 1;
        }
    }
    return 0;
}

__declspec(naked) static void unload_stub(void)
{
    __asm {
        pushad
        push eax
        call unload_veto
        add esp, 4
        test eax, eax
        popad
        jnz keep
        jmp dword ptr [o_unload]
    keep:
        ret
    }
}

static int patch_call(BYTE *at, BYTE *expect_target, void *to)
{
    DWORD old;
    if (at[0] != 0xE8 || at + 5 + *(int *)(at + 1) != expect_target) return 0;
    VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &old);
    *(int *)(at + 1) = (int)((BYTE *)to - (at + 5));
    VirtualProtect(at, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 5);
    return 1;
}

static void hook_streaming(HMODULE game)
{
    BYTE *g = (BYTE *)game; HMODULE v = GetModuleHandleA("vital.dll");
    void **slot = find_iat(game, "vital.dll", "?clGetFocus@@YAHH@Z");
    if (!slot) slot = find_iat(game, "vital.dll", "clGetFocus");
    if (!slot) slot = find_iat_ord(game, "vital.dll", 15);   /* imported by ordinal 15 */
    g_smbbox = (fn_wldbbox)GetProcAddress(v, "?wldGetSmBBox@@YAXHQAM0@Z");
    g_worigin = (float *)GetProcAddress(v, "?WindowOrigin@@3PAMA");
    if (!g_cl_ent) g_cl_ent = (void ***)GetProcAddress(v, "?cl_ent@@3PAPAVt_entity@@A");
    if (!slot || !g_smbbox || !g_worigin || !g_cl_ent) { logf("streaming: missing slot=%p bbox=%p origin=%p cl_ent=%p, not installed", (void *)slot, (void *)g_smbbox, (void *)g_worigin, (void *)g_cl_ent); return; }
    o_mapnewframe = (fn_void)(g + MNF_FUNC);
    o_unload = (DWORD)(g + UNL_FUNC);
    if (!patch_call(g + UNL_CALL, g + UNL_FUNC, (void *)unload_stub)) { logf("streaming: bytes differ, not installed"); return; }
    if (!vital_load() || !V.clfocus) { logf("streaming: vital exports not ready, not installed"); return; }
    if (*slot != (void *)V.clfocus) { logf("streaming: import slot %p holds %p, not clGetFocus %p, not installed", (void *)slot, *slot, (void *)V.clfocus); return; }
    o_clgetfocus = (fn_getfocus)patch_iat(slot, (void *)my_clgetfocus);
    if (!patch_call(g + MNF_CALL1, g + MNF_FUNC, (void *)map_frame_wrap)) logf("streaming: call site 1 differs");
    if (!patch_call(g + MNF_CALL2, g + MNF_FUNC, (void *)map_frame_wrap)) logf("streaming: call site 2 differs");
    logf("streaming: map parts are loaded around every player, not only the local one");
}

/* ---- host: reject entity creates from guests. clNetworkFrame (vital) at +0x3BA00 does
 * "cmp cl_ent[pid],0 / je create" and the server (stMode 3) then also forwards a guest's create to the other
 * machines. Guests' own entities come from the guest's local world (cars, NPCs, breakables) and became
 * ghost entities on the host (and crashed it). The guest's player is created by the server itself, so a
 * guest never needs to create anything here. The engine's own "already exists" path (+0x3BA0A) cannot be
 * used: after skipping the 11-bit create block it reads more data through the EXISTING entity (vcall +0x4C)
 * and crashed on NULL (0.10). A create also carries unsized class data, so the rest of that packet is
 * dropped (netguard drop path +0x3BCAC, same stack depth). ---- */
#define CC_SITE 0x3BA00
#define CC_SKIP 0x3BA0A
#define CC_NEW  0x3BA22
static DWORD g_cc_skip, g_cc_new;
static int g_cc_rejected;

static int __cdecl create_check(int pid, int from)
{
    static int allowed;
    if (!g_stmode || *g_stmode != 3 || from < 2 || from >= 31) return 0;
    /* the guest's OWN character: gameSvAttach only sends 's' with a pid; the GUEST creates the character
     * with that pid and owns it, so the host has no sv_ent for it. Match the pid in game.dll's player table
     * (+0x100). Without this the host never sees the guest (0.10.1/0.10.2). */
    if (pid > 0 && pid < 4096 && vital_load() &&
        (*(short *)(player_info(from) + 0x100) == pid || is_play(V.sv_ent[pid]))) {
        if (allowed++ < 5) logf("host: allowed guest machine %d to create its own player (pid %d)", from, pid);
        return 0;
    }
    g_cc_rejected++;
    if (g_cc_rejected <= 20 || g_cc_rejected % 500 == 0)
        logf("host: rejected entity create from guest machine %d (pid %d), total %d", from, pid, g_cc_rejected);
    return 1;
}

__declspec(naked) static void create_stub(void)
{
    __asm {
        pushad
        pushfd
        mov eax, dword ptr [esp + 36 + 0x14]
        push eax
        push ebx
        call create_check
        add esp, 8
        test eax, eax
        jnz skip
        popfd
        popad
        push eax
        mov eax, g_cl_ent
        cmp dword ptr [eax + ebx*4], 0
        pop eax
        je make
        jmp dword ptr [g_cc_skip]
    make:
        jmp dword ptr [g_cc_new]
    skip:
        popfd
        popad
        jmp dword ptr [g_ng_drop]
    }
}

static void hook_create_check(void)
{
    BYTE *v = (BYTE *)GetModuleHandleA("vital.dll"), *p; DWORD old;
    if (!v || !g_cl_ent || !g_ng_drop) { logf("create check: netguard not installed, not installed either"); return; }
    p = v + CC_SITE;
    if (p[0] != 0x83 || p[1] != 0x3C || p[2] != 0x9D || *(DWORD *)(p + 3) != (DWORD)g_cl_ent || p[7] != 0 ||
        p[8] != 0x74 || p + 10 + (signed char)p[9] != v + CC_NEW) { logf("create check: bytes differ, not installed"); return; }
    g_cc_skip = (DWORD)(v + CC_SKIP); g_cc_new = (DWORD)(v + CC_NEW);
    jmp_hook(p, (void *)create_stub);
    VirtualProtect(p + 5, 5, PAGE_EXECUTE_READWRITE, &old); memset(p + 5, 0x90, 5); VirtualProtect(p + 5, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 10);
    logf("host: guest entity creates are rejected (no ghost entities)");
}

/* ---- client: entities the client creates itself (map objects via t_entity::read, NPC spawners, sun...)
 * call EN_GetFreePID(2) = a GLOBAL pid (1..0xC00). Global pids belong to the server; when the server's create
 * for the same pid arrives, clNetworkFrame skips it because the slot is taken. That is why the guest never
 * saw the host's player or the host's NPCs. In stMode 4 we hand out LOCAL pids (0xC01..0xFFE) instead; if
 * the local range is full we fall back to the original. Entry bytes: 8B 44 24 04 85 C0 75 0D. ---- */
typedef long (__cdecl *fn_freepid)(int);
static DWORD g_fp_back;
static int g_fp_local, g_fp_fallback;

__declspec(naked) static long __cdecl freepid_orig(int type)
{
    (void)type;
    __asm {
        mov eax, dword ptr [esp + 4]
        test eax, eax
        jmp dword ptr [g_fp_back]
    }
}

static long __cdecl freepid_hook(int type)
{
    if (type == 2 && g_stmode && *g_stmode == 4) {
        long r = freepid_orig(1);
        if (r) { g_fp_local++; return r; }
        if (g_fp_fallback++ < 5) logf("client: local pid range full, using a global pid");
    }
    return freepid_orig(type);
}

static void hook_freepid(void)
{
    static const BYTE want[] = { 0x8B,0x44,0x24,0x04,0x85,0xC0,0x75,0x0D };
    HMODULE vm = GetModuleHandleA("vital.dll");
    BYTE *p = vm ? (BYTE *)GetProcAddress(vm, "EN_GetFreePID") : NULL;
    if (!g_stmode && vm) g_stmode = (int *)GetProcAddress(vm, "?stMode@@3HA");
    if (!p || !g_stmode) { logf("client local pids: EN_GetFreePID not found, not installed"); return; }
    if (memcmp(p, want, sizeof want)) { logf("client local pids: bytes differ, not installed"); return; }
    g_fp_back = (DWORD)(p + 6);
    jmp_hook(p, (void *)freepid_hook);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    logf("client: its own entities get local pids (server entities can now be created on the client)");
}

/* ---- probe: samples the main thread every 2 s to see where a stuck load is waiting ---- */
static DWORD g_main_tid;

static void addr_name(DWORD a, char *out)
{
    HMODULE m = NULL; char p[MAX_PATH], *s;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)a, &m) && m) {
        GetModuleFileNameA(m, p, MAX_PATH); s = strrchr(p, 92);
        sprintf(out, "%s+%lX", s ? s + 1 : p, a - (DWORD)m);
    } else sprintf(out, "%08lX", a);
}

static DWORD WINAPI probe_thread(LPVOID u)
{
    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, g_main_tid);
    for (;;) {
        CONTEXT c; char line[4096], nm[128]; DWORD *ebp; int i;
        BYTE *vit = (BYTE *)GetModuleHandleA("vital.dll");
        Sleep(2000);
        if (!th) { logf("probe: cannot open main thread"); return 0; }
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        {   /* 0.16.15: while the main thread is suspended only raw values are copied. Naming them
             * (GetModuleHandleEx = loader lock) waited forever when the main thread was suspended
             * holding that lock (loading files), and the game froze for good. */
            DWORD rets[15]; int nr = 0, k;
            SuspendThread(th);
            if (!GetThreadContext(th, &c)) { ResumeThread(th); continue; }
            rets[nr++] = c.Eip;
            ebp = (DWORD *)c.Ebp;
            for (i = 0; i < 14 && ebp; i++) {
                DWORD *next;
                if (IsBadReadPtr(ebp, 8)) break;
                next = (DWORD *)ebp[0]; rets[nr++] = ebp[1];
                if (next <= ebp) break;
                ebp = next;
            }
            ResumeThread(th);
            addr_name(rets[0], nm); sprintf(line, "probe: eip=%s", nm);
            for (k = 1; k < nr; k++) { addr_name(rets[k], nm); strcat(line, " < "); strcat(line, nm); }
        }
        if (vit) {
            char st[96];
            sprintf(st, " | attached=%d v8988=%d", *(int *)(vit + 0xAB977C), *(int *)(vit + 0xAB8988));
            strcat(line, st);
        }
        if (vital_load()) {
            /* world state: what the local camera/controls point at, and which entities exist */
            static const int slot[4] = { 10, 0, 1, 4 };
            char st[160]; int k, p, n = 0; DWORD t;
            if (!g_cl_ent) { logf("%s", line); continue; }
            sprintf(st, " | stMode=%d", *V.mode); strcat(line, st);
            for (k = 0; k < 4; k++) {
                int f = V.clfocus(slot[k]);
                BYTE *ce = (f > 0 && f < 4096) ? (BYTE *)g_cl_ent[f] : NULL, *se = (f > 0 && f < 4096) ? (BYTE *)V.sv_ent[f] : NULL;
                DWORD ct = ce && !IsBadReadPtr(ce, 12) ? *(DWORD *)(ce + 8) : 0, stt = se && !IsBadReadPtr(se, 12) ? *(DWORD *)(se + 8) : 0;
                sprintf(st, " | focus%d=%d cl:%.4s sv:%.4s", slot[k], f, ct ? (char *)&ct : "-", stt ? (char *)&stt : "-");
                strcat(line, st);
            }
            strcat(line, " | players:");
            for (p = 1; p < 4096 && n < 8; p++) {
                BYTE *e = (BYTE *)g_cl_ent[p];
                if (!e || IsBadReadPtr(e, 0x1a8)) continue;
                t = *(DWORD *)(e + 8);
                if (t == 0x706c6179 || (*(int *)(e + 0x1a4) >= 2 && *(int *)(e + 0x1a4) < 31)) {
                    sprintf(st, " cl[%d]=%.4s/o%d", p, (char *)&t, *(int *)(e + 0x1a4)); strcat(line, st); n++;
                }
            }
            for (p = 1, n = 0; p < 4096 && n < 4; p++) {
                BYTE *e = (BYTE *)V.sv_ent[p];
                if (!e || IsBadReadPtr(e, 12)) continue;
                t = *(DWORD *)(e + 8);
                if (t == 0x706c6179) { sprintf(st, " sv[%d]=play", p); strcat(line, st); n++; }
            }
            {   /* sync diagnostics: entity counts per range; on the host, how many networked entities are
                 * queued for machine 2 (column 1): bits==0 none, bit2 blocked, else pending/sent */
                int cg = 0, clc = 0, sg = 0, sl = 0, net = 0, b0 = 0, b2 = 0, bok = 0;
                for (p = 1; p < 4096; p++) {
                    BYTE *e = (BYTE *)V.sv_ent[p];
                    if (g_cl_ent[p]) { if (p <= 0xC00) cg++; else clc++; }
                    if (!e) continue;
                    if (p <= 0xC00) sg++; else sl++;
                    if (!IsBadReadPtr(e, 0x1a8) && (e[0x39] & 0x80) && *(int *)(e + 0x1a4) == 0 && p <= 0xC00) {
                        BYTE b = V.sv_bits[p * 31 + 1];
                        net++; if (!b) b0++; else if (b & 2) b2++; else bok++;
                    }
                }
                sprintf(st, " | ents cl:%d+%d sv:%d+%d | net:%d m2col[none %d, blocked %d, ok %d]", cg, clc, sg, sl, net, b0, b2, bok);
                strcat(line, st);
                if (V.sv_ent[101] && !IsBadReadPtr(V.sv_ent[101], 0x1a8)) {
                    BYTE *e = (BYTE *)V.sv_ent[101];
                    sprintf(st, " | p101 f39=%02x own=%d bits=%02x %02x %02x", e[0x39], *(int *)(e + 0x1a4),
                            V.sv_bits[101 * 31], V.sv_bits[101 * 31 + 1], V.sv_bits[101 * 31 + 2]);
                    strcat(line, st);
                }
            }
        }
        logf("%s", line);
    }
}

HRESULT WINAPI DirectInputCreateA(HINSTANCE h, DWORD v, LPVOID *o, LPUNKNOWN u)
{
    load_real();
    install_hooks();
    if (!g_real_create) return E_FAIL;
    return g_real_create(h, v, o, u);
}

static void read_config(void)
{
    char *s;
    GetModuleFileNameA(NULL, g_dir, MAX_PATH);
    s = strrchr(g_dir, 92); if (s) s[1] = 0;
    sprintf(g_ini, "%sbp_coop.ini", g_dir);
    GetPrivateProfileStringA("coop", "mode", "off", g_mode, sizeof g_mode, g_ini);
    GetPrivateProfileStringA("coop", "host_ip", "127.0.0.1", g_ip, sizeof g_ip, g_ini);
    GetPrivateProfileStringA("coop", "name", "PLAYER", g_name, sizeof g_name, g_ini);
    g_maxplayers = GetPrivateProfileIntA("coop", "max_players", 4, g_ini);
    g_two = GetPrivateProfileIntA("coop", "allow_two_instances", 0, g_ini);
    g_keep_ctf = GetPrivateProfileIntA("coop", "keep_ctf_mode", 0, g_ini);
    g_spawn_near_host = GetPrivateProfileIntA("coop", "spawn_near_host", 0, g_ini);
    /* mode=auto (testing on one PC): the first copy hosts, the second joins 127.0.0.1 */
    if (!_stricmp(g_mode, "auto")) {
        HANDLE m = CreateMutexA(NULL, FALSE, "BPCoopHostRunning");
        if (m && GetLastError() == ERROR_ALREADY_EXISTS) {
            strcpy(g_mode, "join"); strcpy(g_ip, "127.0.0.1"); strcpy(g_name, "GUEST");
        } else {
            strcpy(g_mode, "host"); strcpy(g_name, "HOST");
        }
        g_two = 1;
    }
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r)
{
    if (why == DLL_PROCESS_ATTACH) {
        char lp[MAX_PATH];
        DisableThreadLibraryCalls(h);
        read_config();
        sprintf(lp, "%sCoopTest", g_dir); CreateDirectoryA(lp, NULL);
        sprintf(lp, "%sCoopTest\\bp_coop_%lu.log", g_dir, GetCurrentProcessId());
        g_log = fopen(lp, "w");
        logf("bp_coop 0.16.23 loaded, pid %lu. mode=%s host_ip=%s name=%s max_players=%d two_instances=%d",
             GetCurrentProcessId(), g_mode, g_ip, g_name, g_maxplayers, g_two);
        install_hooks();
        g_main_tid = GetCurrentThreadId();
        hook_frame_limiter();
        if (GetPrivateProfileIntA("coop", "log_console", 0, g_ini)) hook_console();
        if (_stricmp(g_mode, "off") && GetPrivateProfileIntA("coop", "net_guard", 1, g_ini)) hook_netguard();
        if (!_stricmp(g_mode, "host") && GetPrivateProfileIntA("coop", "host_reject_guest_creates", 1, g_ini)) hook_create_check();
        if (!_stricmp(g_mode, "join") && GetPrivateProfileIntA("coop", "client_local_pids", 1, g_ini)) hook_freepid();
        if (!_stricmp(g_mode, "host")) CreateThread(NULL, 0, hotkey_thread, NULL, 0, NULL);
        if (GetPrivateProfileIntA("coop", "probe", 0, g_ini))
            CreateThread(NULL, 0, probe_thread, NULL, 0, NULL);
    } else if (why == DLL_PROCESS_DETACH) {
        /* who is exiting: scan our stack for return addresses into game modules */
        DWORD *sp = (DWORD *)&h, a; int i, n = 0; char line[2048], nm[128];
        sprintf(line, "process exit (%s), stack:", r ? "ExitProcess" : "FreeLibrary");
        for (i = 0; i < 8192 && n < 24; i++) {
            if (IsBadReadPtr(sp + i, 4)) break;
            a = sp[i];
            {   HMODULE m = NULL; char p[MAX_PATH], *b;
                if (a < 0x10000 || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m) || !m) continue;
                GetModuleFileNameA(m, p, MAX_PATH); b = strrchr(p, 92); b = b ? b + 1 : p;
                if (_stricmp(b, "Xenus.exe") && _stricmp(b, "game.dll") && _stricmp(b, "vital.dll")) continue;
                addr_name(a, nm); strcat(line, " "); strcat(line, nm); n++;
            }
        }
        logf("%s", line);
    }
    return TRUE;
}

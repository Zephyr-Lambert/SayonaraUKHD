/* Vtable hooking. D3D11 objects of one type share a vtable, so the original function
   is remembered per (vtable, slot) and looked up again inside each hook.

   original() runs on every hooked call, so it is lock-free: entries are only ever
   appended, and each entry is fully written before hookCount is published and before
   the vtable slot is swapped to point at the hook. */
#define MAX_HOOKS 128u

struct Hook {
    void **table;
    unsigned slot;
    void *original; /* what the hook calls; may be updated by repairHooks() */
    void *fn;       /* the mod's hook function placed in the slot */
};
static struct Hook hooks[MAX_HOOKS];
static volatile LONG hookCount;

static void repairHooks(void);

static void *original(void *obj, unsigned slot) {
    void **v = *(void ***)obj;
    LONG n = hookCount;
    void *found = NULL;
    BOOL replaced = FALSE;
    /* One pass both finds this hook's original and notices any hook Windows has overwritten
       since the last call, so repairs happen within a few calls instead of once per frame. */
    for (LONG i = 0; i < n; i++) {
        if (hooks[i].table == v && hooks[i].slot == slot)
            found = hooks[i].original;
        if (hooks[i].table[hooks[i].slot] != hooks[i].fn)
            replaced = TRUE;
    }
    if (replaced)
        repairHooks();
    return found;
}

static void patch(void *obj, unsigned slot, void *fn) {
    if (!obj)
        return;
    void **v = *(void ***)obj;
    DWORD old;
    EnterCriticalSection(&lock);
    for (LONG i = 0; i < hookCount; i++)
        if (hooks[i].table == v && hooks[i].slot == slot) {
            LeaveCriticalSection(&lock);
            return; /* already hooked through another object sharing this vtable */
        }
    if (hookCount >= (LONG)MAX_HOOKS || !VirtualProtect(&v[slot], sizeof(void *), PAGE_READWRITE, &old)) {
        LeaveCriticalSection(&lock);
        logline(FALSE, "HOOK FAILED slot=%u error=%lu", slot, GetLastError());
        return;
    }
    hooks[hookCount] = (struct Hook){v, slot, v[slot], fn};
    InterlockedIncrement(&hookCount); /* full barrier: entry visible before the slot swap */
    InterlockedExchangePointer((PVOID volatile *)&v[slot], fn);
    DWORD ignored;
    BOOL restored = VirtualProtect(&v[slot], sizeof(void *), old, &ignored);
    LeaveCriticalSection(&lock);
    logline(FALSE, "HOOK installed slot=%u protectionRestored=%d", slot, restored);
}

/* ---- Hook repair ---------------------------------------------------------------------------

   On native Windows D3D11, some of the mod's vtable entries (Draw, DrawIndexed,
   OMSetRenderTargets, RSSetViewports, RSSetScissorRects) are overwritten shortly after the
   game starts, without calling the mod's hook any more. repairHooks() runs once per Present,
   puts the mod's hooks back, and logs which module the replacement came from.

   The new function becomes the hook's original only if it belongs to Windows (the D3D runtime
   or a driver under the Windows folder), since those never call back into the mod. A
   replacement from any other program is skipped (the hook keeps calling the function it
   already had), so two hooks can never end up calling each other in a loop. */
static volatile LONG hookRepairs, hookRepairsBySlot[64];

static BOOL moduleOf(void *address, char *name, size_t size, BOOL *windows) {
    HMODULE m = NULL;
    wchar_t path[MAX_PATH];
    *windows = FALSE;
    snprintf(name, size, "unknown");
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)address, &m) ||
        !GetModuleFileNameW(m, path, MAX_PATH))
        return FALSE;
    wchar_t windir[MAX_PATH];
    UINT n = GetWindowsDirectoryW(windir, MAX_PATH);
    *windows = n && n < MAX_PATH && _wcsnicmp(path, windir, n) == 0 && path[n] == L'\\';
    WideCharToMultiByte(CP_UTF8, 0, path, -1, name, (int)size, NULL, NULL);
    return TRUE;
}

static void repairHooks(void) {
    static void *reported[32];
    static unsigned reportedCount;
    LONG n = hookCount;
    for (LONG i = 0; i < n; i++) {
        struct Hook *h = &hooks[i];
        void *now = h->table[h->slot];
        if (now == h->fn)
            continue;
        BOOL fromWindows;
        char module[MAX_PATH * 3];
        moduleOf(now, module, sizeof(module), &fromWindows);
        BOOL seen = FALSE;
        for (unsigned k = 0; k < reportedCount; k++)
            if (reported[k] == now)
                seen = TRUE;
        if (!seen) {
            if (reportedCount < 32)
                reported[reportedCount++] = now;
            logline(FALSE, "HOOK REPAIR slot=%u was replaced by %s (%s); %s", h->slot, module,
                    fromWindows ? "Windows" : "other program",
                    fromWindows ? "hook restored on top of it" : "hook restored, replacement skipped");
        }
        EnterCriticalSection(&lock);
        DWORD old, ignored;
        if (VirtualProtect(&h->table[h->slot], sizeof(void *), PAGE_READWRITE, &old)) {
            if (fromWindows)
                InterlockedExchangePointer((PVOID volatile *)&h->original, now);
            InterlockedExchangePointer((PVOID volatile *)&h->table[h->slot], h->fn);
            VirtualProtect(&h->table[h->slot], sizeof(void *), old, &ignored);
            InterlockedIncrement(&hookRepairs);
            if (h->slot < 64)
                InterlockedIncrement(&hookRepairsBySlot[h->slot]);
        }
        LeaveCriticalSection(&lock);
    }
}

/* "slot:count slot:count ..." for the log. */
static void hookRepairSummary(char *out, size_t size) {
    size_t used = 0;
    out[0] = 0;
    for (unsigned i = 0; i < 64 && used + 16 < size; i++)
        if (hookRepairsBySlot[i])
            used += (size_t)snprintf(out + used, size - used, " %u:%ld", i, hookRepairsBySlot[i]);
    if (!used)
        snprintf(out, size, " none");
}

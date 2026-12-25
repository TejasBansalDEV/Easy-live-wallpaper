/* One small exe, several roles. Only the resident stays in memory; choosing and
 * converting run as separate processes that give everything back on exit. */
#include "app.h"
#include <psapi.h>
#include <shellapi.h>
#include <stdio.h>
#include <x86intrin.h>

static HKEY cfg_key(void)
{
    static HKEY k;
    if (!k && RegCreateKeyExW(HKEY_CURRENT_USER, REG_KEY, 0, NULL, 0, KEY_READ | KEY_WRITE, NULL, &k, NULL)) k = NULL;
    return k;
}
DWORD cfg_get(const wchar_t *name, DWORD def)
{
    DWORD v, n = sizeof v, type;
    if (RegQueryValueExW(cfg_key(), name, NULL, &type, (BYTE *)&v, &n) || type != REG_DWORD || v > 2) return def;
    return v;
}
void cfg_set(const wchar_t *name, DWORD v) { RegSetValueExW(cfg_key(), name, 0, REG_DWORD, (BYTE *)&v, sizeof v); }
void cfg_get_str(const wchar_t *name, wchar_t *out, DWORD cch)
{
    DWORD n = (cch - 1) * 2, type;
    if (RegQueryValueExW(cfg_key(), name, NULL, &type, (BYTE *)out, &n) || type != REG_SZ) n = 0;
    out[n / 2] = 0;
}
void cfg_set_str(const wchar_t *name, const wchar_t *v)
{
    RegSetValueExW(cfg_key(), name, 0, REG_SZ, (const BYTE *)v, (DWORD)(lstrlenW(v) + 1) * 2);
}

void data_path(const wchar_t *file, wchar_t out[MAX_PATH])
{
    wchar_t base[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (!n || n > MAX_PATH - 60) GetTempPathW(MAX_PATH - 60, base);
    _snwprintf(out, MAX_PATH, L"%ls\\EasyLiveWallpaper", base);
    CreateDirectoryW(out, NULL);
    lstrcatW(out, L"\\");
    lstrcatW(out, file);
}

void spawn_self(const wchar_t *args)
{
    wchar_t exe[MAX_PATH], cmd[MAX_PATH * 2];
    STARTUPINFOW si = { 0 };
    PROCESS_INFORMATION pi;
    si.cb = sizeof si;
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    _snwprintf(cmd, MAX_PATH * 2, L"\"%ls\" %ls", exe, args);
    cmd[MAX_PATH * 2 - 1] = 0;
    if (CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

void cpu_clock(CpuClock *c)
{
    QueryPerformanceCounter(&c->qpc);
    c->tsc = __rdtsc();
}
double cpu_ms(HANDLE process, const CpuClock *since)
{
    CpuClock now;
    LARGE_INTEGER f;
    ULONG64 cycles = 0;
    double ms;
    cpu_clock(&now);
    QueryPerformanceFrequency(&f);
    ms = (double)(now.qpc.QuadPart - since->qpc.QuadPart) * 1000 / (double)f.QuadPart;
    if (ms <= 0 || !QueryProcessCycleTime(process, &cycles)) return 0;
    return (double)cycles / ((double)(now.tsc - since->tsc) / ms);
}

/* "--status": one line of numbers, for the curious and for the tests. */
static int print_status(HWND ctl)
{
    char line[256];
    DWORD pid = 0, wrote, st;
    HANDLE p;
    PROCESS_MEMORY_COUNTERS_EX mc = { 0 };
    CpuClock clock;
    double cpu = 0;
    int n;
    if (!ctl) n = snprintf(line, sizeof line, "not running\r\n");
    else {
        st = (DWORD)SendMessageW(ctl, WM_GET_STATUS, 0, 0);
        GetWindowThreadProcessId(ctl, &pid);
        if ((p = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid)) != NULL) {
            GetProcessMemoryInfo(p, (PROCESS_MEMORY_COUNTERS *)&mc, sizeof mc);
            cpu_clock(&clock);
            Sleep(100); /* long enough to learn the cycle counter's speed */
            cpu = cpu_ms(p, &clock);
            CloseHandle(p);
        }
        n = snprintf(line, sizeof line, "state=\"%ls\" step=%lu visible=%lu%% ram_kb=%lu peak_kb=%lu private_kb=%lu cpu_ms=%lu pid=%lu\r\n",
                     reason_text[(st & 255) < R_COUNT ? st & 255 : 0], (unsigned long)(st >> 8 & 255), (unsigned long)(st >> 16),
                     (unsigned long)(mc.WorkingSetSize >> 10), (unsigned long)(mc.PeakWorkingSetSize >> 10),
                     (unsigned long)(mc.PrivateUsage >> 10),
                     (unsigned long)cpu, (unsigned long)pid);
    }
    AttachConsole(ATTACH_PARENT_PROCESS);
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, (DWORD)n, &wrote, NULL);
    return ctl ? 0 : 1;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, LPWSTR cmdline, int show)
{
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc), file[MAX_PATH];
    const wchar_t *a = argc > 1 ? argv[1] : L"";
    HWND ctl = FindWindowW(CTL_CLASS, NULL);
    (void)prev; (void)cmdline; (void)show;

    if (!lstrcmpiW(a, L"--status")) return print_status(ctl);
    if (!lstrcmpiW(a, L"--quit")) {
        DWORD pid = 0;
        HANDLE p;
        if (!ctl) return 0;
        GetWindowThreadProcessId(ctl, &pid);
        p = OpenProcess(SYNCHRONIZE, FALSE, pid);
        SendMessageW(ctl, WM_CLOSE, 0, 0);
        if (p) WaitForSingleObject(p, 5000); /* so that it can be started again right away */
        return 0;
    }
    if (!lstrcmpiW(a, L"--pause")) { if (ctl) SendMessageW(ctl, WM_SET_PAUSE, 1, 0); return 0; }
    if (!lstrcmpiW(a, L"--play")) { if (ctl) SendMessageW(ctl, WM_SET_PAUSE, 0, 0); return 0; }
    if (!lstrcmpiW(a, L"--run")) return player_main(inst, 0);
    if (!lstrcmpiW(a, L"--convert") && argc > 2) return convert_main(inst, argv[2]);
    if (!lstrcmpiW(a, L"--again")) {
        cfg_get_str(L"Source", file, MAX_PATH);
        return file[0] ? convert_main(inst, file) : 1;
    }
    if (!lstrcmpiW(a, L"--pick") || (!a[0] && ctl)) /* started again: change wallpaper */
        return pick_file(file, MAX_PATH) ? convert_main(inst, file) : 0;
    if (a[0] && a[0] != L'-') return convert_main(inst, a); /* file dropped on the exe */
    return player_main(inst, 1);
}

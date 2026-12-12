/* Phase 4, other environments (plan §5.8): who each process runs as (ident), and clients started
 * with a restricted token (restrict). Session 0 and containers are arranged by run.ps1; these
 * probes run inside them unchanged.
 *
 * Identities are recorded without names: the user as a kind (system, local-service,
 * network-service, user with its last relative id, other), the integrity level's relative id,
 * the session, elevation, the process and native machines, and the image path (normalised on
 * publication). */
#include "common.h"

#include <sddl.h>
#include <userenv.h>

static int unsupported(const char *why)
{
    rec_begin("unsupported");
    rec_str("why", why);
    rec_end();
    return ST_UNSUPPORTED;
}

static void sid_kind(PSID sid, char *out, size_t n)
{
    PUCHAR cnt;
    if (IsWellKnownSid(sid, WinLocalSystemSid))
        snprintf(out, n, "system");
    else if (IsWellKnownSid(sid, WinLocalServiceSid))
        snprintf(out, n, "local-service");
    else if (IsWellKnownSid(sid, WinNetworkServiceSid))
        snprintf(out, n, "network-service");
    else if ((cnt = GetSidSubAuthorityCount(sid)) && *cnt >= 2 && *GetSidSubAuthority(sid, 0) == 21)
        snprintf(out, n, "user-rid-%lu", (unsigned long)*GetSidSubAuthority(sid, *cnt - 1));
    else if (cnt && *cnt >= 1)
        snprintf(out, n, "other-%lu-%lu", (unsigned long)GetSidIdentifierAuthority(sid)->Value[5],
                 (unsigned long)*GetSidSubAuthority(sid, 0));
    else
        snprintf(out, n, "unknown");
}

static void rec_identity(const char *who, HANDLE proc, DWORD pid)
{
    HANDLE tok = NULL;
    BOOL ok = proc && OpenProcessToken(proc, TOKEN_QUERY, &tok);
    DWORD err = ok ? 0 : GetLastError(), len = 0, sess = 0, sess2 = (DWORD)-1;
    union {
        TOKEN_USER u;
        TOKEN_MANDATORY_LABEL l;
        char pad[256];
    } b;
    TOKEN_ELEVATION el;
    DWORD isac = 0;
    char kind[48] = "";
    USHORT pm = 0, nm = 0;
    WCHAR img[MAX_PATH];
    DWORD il = MAX_PATH;

    rec_begin("identity");
    rec_str("who", who);
    rec_bool("token_ok", ok);
    if (!ok)
        rec_int("token_err", err);
    if (ok) {
        if (GetTokenInformation(tok, TokenUser, &b, sizeof b, &len)) {
            sid_kind(b.u.User.Sid, kind, sizeof kind);
            rec_str("user_kind", kind);
        }
        if (GetTokenInformation(tok, TokenIntegrityLevel, &b, sizeof b, &len)) {
            PUCHAR c = GetSidSubAuthorityCount(b.l.Label.Sid);
            rec_hex("integrity_rid", *GetSidSubAuthority(b.l.Label.Sid, *c - 1));
        }
        if (GetTokenInformation(tok, TokenSessionId, &sess, sizeof sess, &len))
            rec_int("token_session", sess);
        if (GetTokenInformation(tok, TokenElevation, &el, sizeof el, &len))
            rec_bool("elevated", el.TokenIsElevated);
        if (GetTokenInformation(tok, TokenIsAppContainer, &isac, sizeof isac, &len))
            rec_bool("app_container", isac != 0);
        CloseHandle(tok);
    }
    if (ProcessIdToSessionId(pid, &sess2))
        rec_int("session", sess2);
    if (proc && IsWow64Process2(proc, &pm, &nm)) {
        rec_hex("process_machine", pm);
        rec_hex("native_machine", nm);
    }
    if (proc && QueryFullProcessImageNameW(proc, 0, img, &il))
        rec_wstr("image_file", img);
    rec_end();
}

/* Arms: "-". The probe process, its pseudoconsole host and a client. */
int probe_ident(const char *arm)
{
    arm_t a;
    sess_opts o;
    (void)arm;

    rec_identity("self", GetCurrentProcess(), GetCurrentProcessId());
    sess_default_opts(&o);
    if (!arm_start(&a, &o, "idle", 1, FALSE) || !arm_wait_ready(&a, 10000)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    rec_identity("host", a.s.host.h, a.s.host.pid);
    rec_identity("client", a.s.child.h, a.s.pi.dwProcessId);
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    return arm_finish(&a);
}

/* ---------- restricted clients ---------- */

static HANDLE own_token(int low)
{
    HANDLE t = NULL, dup = NULL;
    SID_IDENTIFIER_AUTHORITY ml = SECURITY_MANDATORY_LABEL_AUTHORITY;
    PSID low_sid = NULL;
    TOKEN_MANDATORY_LABEL tml;
    BOOL ok;

    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT, &t))
        return NULL;
    ok = DuplicateTokenEx(t, TOKEN_ALL_ACCESS, NULL, SecurityImpersonation, TokenPrimary, &dup);
    CloseHandle(t);
    if (!ok)
        return NULL;
    if (low) {
        AllocateAndInitializeSid(&ml, 1, SECURITY_MANDATORY_LOW_RID, 0, 0, 0, 0, 0, 0, 0, &low_sid);
        tml.Label.Attributes = SE_GROUP_INTEGRITY;
        tml.Label.Sid = low_sid;
        ok = low_sid && SetTokenInformation(dup, TokenIntegrityLevel, &tml, sizeof tml + GetLengthSid(low_sid));
        rec_begin("token-lowered");
        rec_bool("ok", ok);
        rec_int("err", ok ? 0 : GetLastError());
        rec_end();
        if (low_sid)
            FreeSid(low_sid);
    }
    return dup;
}

/* Arms: same (CreateProcessAsUserW with a duplicate of the probe's own token), lowil (the same at
 * low integrity), appcontainer (CreateProcessW in a fresh AppContainer profile). The client
 * reports through the console itself, so a client that cannot write the record ring is still
 * heard: creating the client, writing its log and using the console are recorded apart. */
int probe_restrict(const char *arm)
{
    arm_t a;
    sess_opts o;
    STARTUPINFOEXW si;
    SIZE_T size = 0;
    PROCESS_INFORMATION pi;
    SECURITY_CAPABILITIES caps;
    PSID ac_sid = NULL;
    WCHAR cmd[1200], profile[64];
    HANDLE tok = NULL;
    BOOL ok = FALSE;
    DWORD err = 0;
    int appc = strcmp(arm, "appcontainer") == 0, nattr = appc ? 2 : 1, found;
    HRESULT ac_hr = S_OK;
    size_t off;
    LONG64 t, end;

    if (!appc && strcmp(arm, "same") != 0 && strcmp(arm, "lowil") != 0)
        return unsupported("bad arm");
    sess_default_opts(&o);
    if (!arm_start(&a, &o, NULL, 1, FALSE)) {
        arm_finish(&a);
        return ST_SETUP_FAILED;
    }
    if (appc) {
        swprintf(profile, 64, L"conprobe.ac.%08lx", (unsigned long)(ticks() & 0xffffffff));
        ac_hr = CreateAppContainerProfile(profile, L"conprobe", L"conprobe", NULL, 0, &ac_sid);
        rec_begin("appcontainer");
        rec_hex("hresult", (unsigned long)ac_hr);
        rec_end();
        if (FAILED(ac_hr)) {
            arm_finish(&a);
            return unsupported("no AppContainer profile");
        }
        memset(&caps, 0, sizeof caps);
        caps.AppContainerSid = ac_sid;
    } else {
        tok = own_token(strcmp(arm, "lowil") == 0);
        if (!tok) {
            rec_begin("error");
            rec_str("what", "no token");
            rec_int("err", GetLastError());
            rec_end();
            arm_finish(&a);
            return ST_SETUP_FAILED;
        }
    }
    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    InitializeProcThreadAttributeList(NULL, (DWORD)nattr, 0, &size);
    si.lpAttributeList = HeapAlloc(GetProcessHeap(), 0, size);
    if (si.lpAttributeList && InitializeProcThreadAttributeList(si.lpAttributeList, (DWORD)nattr, 0, &size) &&
        UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, a.s.pc, sizeof a.s.pc,
                                  NULL, NULL) &&
        (!appc || UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, &caps,
                                            sizeof caps, NULL, NULL))) {
        swprintf(cmd, 1200, L"\"%ls\" envcheck ring=%hs ev=-", g_child_exe, a.rh.name);
        memset(&pi, 0, sizeof pi);
        t = ticks();
        ok = appc ? CreateProcessW(NULL, cmd, NULL, NULL, FALSE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
                                   &si.StartupInfo, &pi)
                  : CreateProcessAsUserW(tok, NULL, cmd, NULL, NULL, FALSE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
                                         &si.StartupInfo, &pi);
        err = ok ? 0 : GetLastError();
        DeleteProcThreadAttributeList(si.lpAttributeList);
    } else {
        err = GetLastError();
    }
    if (si.lpAttributeList)
        HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
    rec_begin("restricted-spawn");
    rec_str("how", appc ? "appcontainer" : "as-user");
    rec_bool("ok", ok);
    rec_int("err", err);
    rec_end();
    if (ok) {
        CloseHandle(pi.hThread);
        proc_adopt(&a.s.child, pi.hProcess, pi.dwProcessId);
        a.s.pi = pi;
        a.s.pi.hThread = NULL;
        a.s.spawned = 1;
        a.s.handles_open++; /* the ledger counts the child's handle, as sess_spawn does */
        a.s.t_spawn = t;
        rec_identity("client", pi.hProcess, pi.dwProcessId);
        end = ticks() + 10 * g_qpf.QuadPart;
        while (!(found = sess_output_has(&a.s, "<<ENV ", &off, NULL)) && ticks() < end)
            Sleep(10);
        rec_begin("env-marker");
        rec_bool("in_output", found);
        rec_end();
        sess_set_phase(&a.s, 1);
        sess_write(&a.s, "hi\r", 3, "line", 1);
        end = ticks() + 5 * g_qpf.QuadPart;
        while (!(found = sess_output_has(&a.s, "<<ECHO ", &off, NULL)) && ticks() < end)
            Sleep(10);
        rec_begin("echo-marker");
        rec_bool("in_output", found);
        rec_end();
        arm_wait_child(&a, 5000, 300, "child-run");
    }
    sess_close(&a.s, 10000);
    arm_wait3(&a, a.s.t_close_start, 5000, 0, "after-close");
    if (tok)
        CloseHandle(tok);
    if (appc) {
        HRESULT d = DeleteAppContainerProfile(profile);
        rec_begin("appcontainer-deleted");
        rec_hex("hresult", (unsigned long)d);
        rec_end();
        if (ac_sid)
            FreeSid(ac_sid);
    }
    return arm_finish(&a);
}

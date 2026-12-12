/* Process trees and lifetime (plan §5.4): what keeps a pseudoconsole's host alive and what ends
 * it, with one and two clients, released and retained; control events across process groups;
 * and job objects around the client alone or around the whole pseudoconsole.
 *
 * The clients are conchild in mode "tree", commanded through src/common/tree.h. Every process
 * is observed through its own handle, opened when its READY record appears; exits are timed by
 * polling every millisecond. Two combinations cannot be observed and are not run: a client
 * seeing zero clients (it is one), and attaching after the last client has exited (there is no
 * process left to attach to). */
#include "common.h"

#include "tree_host.h"

static const char *role_key[TREE_NROLES] = {"root", "desc", "grp", "new", "att"};

static int unsupported(const char *why)
{
    rec_begin("unsupported");
    rec_str("why", why);
    rec_end();
    return ST_UNSUPPORTED;
}

int tree_setup(tree_t *t)
{
    WCHAR w[200];
    int i;

    memset(t, 0, sizeof *t);
    unique_name(t->name, sizeof t->name, "tree");
    MultiByteToWideChar(CP_UTF8, 0, t->name, -1, w, 200);
    t->map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(tree_cmds), w);
    t->tc = t->map ? (tree_cmds *)MapViewOfFile(t->map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(tree_cmds))
                   : NULL;
    for (i = 0; i < TREE_NROLES; i++) {
        char n[200];
        snprintf(n, sizeof n, "%s-%c", t->name, TREE_ROLES[i]);
        MultiByteToWideChar(CP_UTF8, 0, n, -1, w, 200);
        t->ev[i] = CreateEventW(NULL, FALSE, FALSE, w);
    }
    rec_begin("tree-setup");
    rec_bool("map_ok", t->tc != NULL);
    for (i = 0; i < TREE_NROLES && t->ev[i]; i++)
        ;
    rec_bool("events_ok", i == TREE_NROLES);
    rec_end();
    return t->tc && i == TREE_NROLES;
}

void tree_destroy(tree_t *t)
{
    int i;
    for (i = 0; i < TREE_NROLES; i++) {
        proc_close(&t->p[i]);
        if (t->ev[i])
            CloseHandle(t->ev[i]);
        if (t->extra[i].hProcess)
            CloseHandle(t->extra[i].hProcess);
        if (t->extra[i].hThread)
            CloseHandle(t->extra[i].hThread);
    }
    if (t->tc)
        UnmapViewOfFile(t->tc);
    if (t->map)
        CloseHandle(t->map);
}

/* Sends a command; with wait_ms, waits for the process's "done" record. Returns 1 if seen. */
int tree_cmd(tree_t *t, char role, LONG cmd, LONG a, LONG b, LONG c, DWORD wait_ms)
{
    int k = tree_role_index(role);
    tree_slot *slot = &t->tc->slot[k];
    LONG seq;
    LONG64 t0 = ticks(), idx = 0;
    char prefix[48];

    slot->cmd = cmd;
    slot->a = a;
    slot->b = b;
    slot->c = c;
    seq = InterlockedIncrement(&slot->seq);
    SetEvent(t->ev[k]);
    if (wait_ms) {
        snprintf(prefix, sizeof prefix, "done role=%c seq=%ld ", role, (long)seq);
        idx = ring_wait(&t->a.rh, prefix, 1, wait_ms);
    }
    rec_begin("tree-cmd");
    rec_str("role", (char[2]){role, 0});
    rec_int("cmd", cmd);
    rec_int("a", a);
    rec_int("seq", seq);
    rec_int("t", t0);
    rec_bool("waited", wait_ms != 0);
    rec_bool("done_seen", idx != 0);
    rec_end();
    return idx != 0;
}

/* Waits for role's READY record and opens its process. */
int tree_ready(tree_t *t, char role, DWORD timeout_ms)
{
    int k = tree_role_index(role);
    char prefix[32], line[RING_DATA + 1];
    unsigned long pid = 0;
    LONG64 idx;

    snprintf(prefix, sizeof prefix, "READY role=%c ", role);
    idx = ring_wait(&t->a.rh, prefix, 1, timeout_ms);
    if (idx && ring_find_last(&t->a.rh, prefix, line, sizeof line))
        sscanf(line + strlen(prefix), "pid=%lu", &pid);
    if (pid && !t->p[k].pid)
        proc_open(&t->p[k], (DWORD)pid);
    rec_begin("tree-ready");
    rec_str("role", (char[2]){role, 0});
    rec_bool("seen", idx != 0);
    rec_bool("handle", t->p[k].h != NULL);
    rec_int("t", ticks());
    rec_end();
    return idx != 0 && t->p[k].h != NULL;
}

/* Polls every 1 ms from t0 until deadline_ms (or, with until_all, until every process has exited
 * and EOF is seen), recording when each exit and EOF was first observed. */
void watch(session *s, watch_t *w, int nw, LONG64 t0, DWORD deadline_ms, int until_all, const char *label)
{
    LONG64 seen[12], eof_t = 0, end = t0 + (LONG64)deadline_ms * g_qpf.QuadPart / 1000;
    int i, done;
    char k[48];

    memset(seen, 0, sizeof seen);
    for (;;) {
        LONG64 now = ticks();
        done = 1;
        for (i = 0; i < nw && i < 12; i++) {
            if (!w[i].p || !w[i].p->h || seen[i])
                continue;
            if (WaitForSingleObject(w[i].p->h, 0) == WAIT_OBJECT_0)
                seen[i] = ticks();
            else
                done = 0;
        }
        if (s && s->reader && !eof_t) {
            if (WaitForSingleObject(s->reader, 0) == WAIT_OBJECT_0)
                eof_t = ticks();
            else
                done = 0;
        }
        if ((until_all && done) || now >= end)
            break;
        Sleep(1);
    }
    rec_begin("tree-watch");
    rec_str("label", label);
    rec_int("t0", t0);
    rec_int("deadline_ms", deadline_ms);
    for (i = 0; i < nw && i < 12; i++) {
        if (!w[i].p || !w[i].p->pid)
            continue;
        snprintf(k, sizeof k, "%s_seen", w[i].name);
        rec_bool(k, seen[i] != 0);
        if (seen[i]) {
            snprintf(k, sizeof k, "%s_seen_t", w[i].name);
            rec_int(k, seen[i]);
        }
        rec_proc(w[i].name, w[i].p, 0);
    }
    if (s) {
        rec_bool("eof_seen", eof_t != 0);
        if (eof_t)
            rec_int("eof_t", eof_t);
    }
    rec_end();
}

/* The roles' processes and the host. */
static int roles_watch(tree_t *t, watch_t *w)
{
    int i, n = 0;
    for (i = 0; i < TREE_NROLES; i++)
        if (t->p[i].pid) {
            w[n].name = role_key[i];
            w[n].p = &t->p[i];
            n++;
        }
    w[n].name = "host";
    w[n].p = &t->a.s.host;
    return n + 1;
}

static void tree_watch(tree_t *t, LONG64 t0, DWORD deadline_ms, int until_all, const char *label)
{
    watch_t w[TREE_NROLES + 1];
    int n = roles_watch(t, w);
    watch(&t->a.s, w, n, t0, deadline_ms, until_all, label);
}

void tree_release(tree_t *t)
{
    LONG64 t0 = ticks();
    HRESULT hr = g_api.release(t->a.s.pc);
    rec_op("release", 1, hr, t0, ticks(), "");
}

void check_mark(tree_t *t, char role, int n, DWORD wait_ms)
{
    char m[32];
    size_t off = 0;
    LONG64 tt = 0, end = ticks() + (LONG64)wait_ms * g_qpf.QuadPart / 1000;
    int found;

    snprintf(m, sizeof m, "<<M-%c-%d>>", role, n);
    while (!(found = sess_output_has(&t->a.s, m, &off, &tt)) && ticks() < end)
        Sleep(5);
    rec_begin("mark-out");
    rec_str("role", (char[2]){role, 0});
    rec_int("mark", n);
    rec_bool("in_output", found);
    if (found)
        rec_int("t", tt);
    rec_end();
}

/* Starts a client from outside: N through the pseudoconsole, A detached and attaching to pid. */
static int start_extra(tree_t *t, char role, DWORD attach_pid)
{
    int k = tree_role_index(role);
    char args[600];
    DWORD err = 0;
    int ok;
    LONG64 t0 = ticks();

    if (role == 'N') {
        snprintf(args, sizeof args, "tree role=N cmd=%s ring=%s ev=-", t->name, t->a.rh.name);
        ok = pc_spawn(t->a.s.pc, NULL, args, 0, 1, FALSE, &t->extra[k], &err);
    } else {
        WCHAR cmd[1200];
        STARTUPINFOW si;
        memset(&si, 0, sizeof si);
        si.cb = sizeof si;
        swprintf(cmd, 1200, L"\"%ls\" tree role=A attach=%lu cmd=%hs ring=%hs ev=-", g_child_exe,
                 (unsigned long)attach_pid, t->name, t->a.rh.name);
        ok = CreateProcessW(NULL, cmd, NULL, NULL, FALSE, DETACHED_PROCESS, NULL, NULL, &si, &t->extra[k]);
        err = ok ? 0 : GetLastError();
    }
    rec_begin("extra-start");
    rec_str("role", (char[2]){role, 0});
    rec_bool("ok", ok);
    rec_int("err", err);
    rec_int("t0", t0);
    rec_int("t1", ticks());
    rec_end();
    if (ok)
        proc_adopt(&t->p[k], t->extra[k].hProcess, t->extra[k].dwProcessId), t->extra[k].hProcess = NULL;
    return ok;
}

/* Every role still running is told to exit, then forced; recorded. */
static int tree_end(tree_t *t)
{
    int i, forced = 0, st;
    char roles[8] = "";

    for (i = TREE_NROLES - 1; i >= 0; i--)
        if (t->p[i].h && proc_state(&t->p[i], 0, NULL) == PS_LIVE)
            tree_cmd(t, TREE_ROLES[i], TC_EXIT, 40 + i, 0, 0, 0);
    for (i = 0; i < TREE_NROLES; i++)
        if (t->p[i].h && proc_state(&t->p[i], 2000, NULL) == PS_LIVE) {
            TerminateProcess(t->p[i].h, 98);
            WaitForSingleObject(t->p[i].h, 2000);
            roles[forced++] = TREE_ROLES[i];
        }
    rec_begin("tree-end");
    rec_int("forced", forced);
    rec_str("forced_roles", roles);
    rec_end();
    st = arm_finish(&t->a);
    tree_destroy(t);
    return st;
}

static int tree_start(tree_t *t, const char *child_args, DWORD spawn_flags)
{
    sess_opts o;
    char args[400];

    if (!tree_setup(t))
        return 0;
    sess_default_opts(&o);
    snprintf(args, sizeof args, "tree cmd=%s %s", t->name, child_args);
    memset(&t->a, 0, sizeof t->a);
    if (!arm_start(&t->a, &o, NULL, 1, FALSE))
        return 0;
    t->a.s.spawn_flags = spawn_flags;
    return sess_spawn(&t->a.s, args, &t->a.rh, NULL, 1, FALSE);
}

/* ---------- lifetime ---------- */

/* Arms: rootexit-keep|rel-1|2, rootdetach-keep|rel-2, lastdetach-keep|rel-1, close-1|2,
 * relaunch-keep, relaunch-rel-alive, relaunch-rel-dead, attach-desc-keep|rel */
static int arm_life(const char *arm)
{
    tree_t t;
    int rel = strstr(arm, "-rel") != NULL, two = 0, ok;
    char kids[8] = "";
    LONG64 t0;

    if (strncmp(arm, "rootexit", 8) == 0 || strncmp(arm, "lastdetach", 10) == 0)
        two = arm[strlen(arm) - 1] == '2';
    else if (strncmp(arm, "close-", 6) == 0)
        two = arm[6] == '2';
    else if (strncmp(arm, "rootdetach", 10) == 0 || strcmp(arm, "relaunch-rel-alive") == 0 ||
             strncmp(arm, "attach-desc", 11) == 0)
        two = 1;
    if (rel && !g_api.release)
        return unsupported("no release function");
    if (two)
        strcpy(kids, "kids=D");
    if (!tree_start(&t, kids, 0)) {
        tree_end(&t);
        return ST_SETUP_FAILED;
    }
    ok = tree_ready(&t, 'R', 10000);
    if (two)
        ok = tree_ready(&t, 'D', 10000) && ok;
    if (!ok) {
        tree_end(&t);
        return ST_SETUP_FAILED;
    }
    tree_cmd(&t, 'R', TC_MEMBERS, 0, 0, 0, 3000);
    if (two)
        tree_cmd(&t, 'D', TC_MEMBERS, 0, 0, 0, 3000);
    tree_cmd(&t, 'R', TC_MARK, 1, 0, 0, 3000);
    check_mark(&t, 'R', 1, 2000);
    if (rel)
        tree_release(&t);

    if (strncmp(arm, "rootexit", 8) == 0 || strncmp(arm, "relaunch", 8) == 0 || strncmp(arm, "attach-desc", 11) == 0) {
        t0 = ticks();
        tree_cmd(&t, 'R', TC_EXIT, 21, 0, 0, 0);
        tree_watch(&t, t0, 2000, 0, "after-root-exit");
        if (strncmp(arm, "attach-desc", 11) == 0) {
            if (start_extra(&t, 'A', t.p[1].pid) && tree_ready(&t, 'A', 5000)) {
                tree_cmd(&t, 'A', TC_MEMBERS, 0, 0, 0, 3000);
                tree_cmd(&t, 'A', TC_MARK, 5, 0, 0, 3000);
                check_mark(&t, 'A', 5, 2000);
            }
            t0 = ticks();
            tree_cmd(&t, 'D', TC_EXIT, 22, 0, 0, 0);
            tree_watch(&t, t0, 2000, 0, "after-desc-exit");
            if (t.p[4].h) {
                tree_cmd(&t, 'A', TC_MEMBERS, 0, 0, 0, 3000);
                t0 = ticks();
                tree_cmd(&t, 'A', TC_EXIT, 25, 0, 0, 0);
                tree_watch(&t, t0, 3000, 0, "after-attacher-exit");
            }
        } else if (strncmp(arm, "relaunch", 8) == 0) {
            if (strcmp(arm, "relaunch-rel-dead") == 0)
                tree_watch(&t, ticks(), 3000, 1, "before-relaunch");
            if (start_extra(&t, 'N', 0)) {
                if (tree_ready(&t, 'N', 5000)) {
                    tree_cmd(&t, 'N', TC_MEMBERS, 0, 0, 0, 3000);
                    tree_cmd(&t, 'N', TC_MARK, 7, 0, 0, 3000);
                    check_mark(&t, 'N', 7, 2000);
                }
                t0 = ticks();
                tree_cmd(&t, 'N', TC_EXIT, 27, 0, 0, 0);
                tree_watch(&t, t0, 2000, 0, "after-new-exit");
            }
            if (two) {
                t0 = ticks();
                tree_cmd(&t, 'D', TC_EXIT, 22, 0, 0, 0);
                tree_watch(&t, t0, 3000, 0, "after-desc-exit");
            }
        } else if (two) {
            tree_cmd(&t, 'D', TC_MEMBERS, 0, 0, 0, 3000);
            tree_cmd(&t, 'D', TC_MARK, 2, 0, 0, 3000);
            check_mark(&t, 'D', 2, 2000);
            t0 = ticks();
            tree_cmd(&t, 'D', TC_EXIT, 22, 0, 0, 0);
            tree_watch(&t, t0, 3000, 0, "after-desc-exit");
        }
    } else if (strncmp(arm, "rootdetach", 10) == 0) {
        tree_cmd(&t, 'R', TC_DETACH, 0, 0, 0, 3000);
        tree_cmd(&t, 'D', TC_MEMBERS, 0, 0, 0, 3000);
        tree_cmd(&t, 'D', TC_MARK, 2, 0, 0, 3000);
        check_mark(&t, 'D', 2, 2000);
        tree_watch(&t, ticks(), 1000, 0, "after-root-detach");
        t0 = ticks();
        tree_cmd(&t, 'D', TC_EXIT, 22, 0, 0, 0);
        tree_watch(&t, t0, 3000, 0, "after-desc-exit");
        t0 = ticks();
        tree_cmd(&t, 'R', TC_EXIT, 21, 0, 0, 0);
        tree_watch(&t, t0, 2000, 0, "after-root-exit");
    } else if (strncmp(arm, "lastdetach", 10) == 0) {
        t0 = ticks();
        tree_cmd(&t, 'R', TC_DETACH, 0, 0, 0, 3000);
        tree_watch(&t, t0, 3000, 0, "after-last-detach");
        t0 = ticks();
        tree_cmd(&t, 'R', TC_EXIT, 21, 0, 0, 0);
        tree_watch(&t, t0, 2000, 0, "after-root-exit");
    } else if (strncmp(arm, "close-", 6) == 0) {
        /* the forced Close, with every client running */
    } else {
        rec_begin("error");
        rec_str("what", "unknown arm");
        rec_end();
        tree_end(&t);
        return 4;
    }
    rec_sample("before-close", &t.a.s);
    sess_close(&t.a.s, 10000);
    tree_watch(&t, t.a.s.t_close_start, 3000, 1, "after-close");
    return tree_end(&t);
}

/* ---------- groups ---------- */

/* Arms: grp-typed-proc-default|optin, grp-typed-raw-optin, grp-bcast-default|optin,
 * grp-break-default|optin, grp-cgroup-default|optin, grp-breakall,
 * grp-reattach-keep-default|optin, grp-reattach-reinstall-optin.
 * The root starts D (its own group) and G (a new group; optin: G re-enables Ctrl+C). */
static int arm_groups(const char *arm)
{
    tree_t t;
    int optin = strstr(arm, "optin") != NULL, raw = strstr(arm, "-raw") != NULL;
    char args[200];
    LONG64 t0;

    snprintf(args, sizeof args, "kids=DG goptin=%d proc=%s reader=%d", optin, raw ? "off" : "on", raw);
    if (!tree_start(&t, args, 0)) {
        tree_end(&t);
        return ST_SETUP_FAILED;
    }
    if (!tree_ready(&t, 'R', 10000) || !tree_ready(&t, 'D', 10000) || !tree_ready(&t, 'G', 10000)) {
        tree_end(&t);
        return ST_SETUP_FAILED;
    }
    tree_cmd(&t, 'R', TC_MEMBERS, 0, 0, 0, 3000);
    sess_set_phase(&t.a.s, 1);
    Sleep(200);
    t0 = ticks();
    if (strncmp(arm, "grp-typed", 9) == 0) {
        sess_write(&t.a.s, "\x03", 1, "ctrl-c", 1);
        rec_op("type-ctrl-c", 1, S_OK, t0, ticks(), "");
    } else if (strncmp(arm, "grp-bcast", 9) == 0) {
        tree_cmd(&t, 'R', TC_GEN, CTRL_C_EVENT, 0, '0', 3000);
    } else if (strncmp(arm, "grp-breakall", 12) == 0) {
        tree_cmd(&t, 'R', TC_GEN, CTRL_BREAK_EVENT, 0, '0', 3000);
    } else if (strncmp(arm, "grp-break", 9) == 0) {
        tree_cmd(&t, 'R', TC_GEN, CTRL_BREAK_EVENT, (LONG)t.p[2].pid, 'G', 3000);
    } else if (strncmp(arm, "grp-cgroup", 10) == 0) {
        tree_cmd(&t, 'R', TC_GEN, CTRL_C_EVENT, (LONG)t.p[2].pid, 'G', 3000);
    } else if (strncmp(arm, "grp-reattach", 12) == 0) {
        tree_cmd(&t, 'G', TC_REATTACH, strstr(arm, "reinstall") != NULL, 0, 0, 3000);
        tree_cmd(&t, 'G', TC_MEMBERS, 0, 0, 0, 3000);
        Sleep(200);
        t0 = ticks();
        tree_cmd(&t, 'R', TC_GEN, CTRL_C_EVENT, 0, '0', 3000);
        Sleep(700);
        tree_cmd(&t, 'R', TC_GEN, CTRL_BREAK_EVENT, 0, '0', 3000);
    } else {
        rec_begin("error");
        rec_str("what", "unknown arm");
        rec_end();
        tree_end(&t);
        return 4;
    }
    tree_watch(&t, t0, 1500, 0, "after-signal");
    tree_cmd(&t, 'R', TC_MARK, 1, 0, 0, 3000);
    check_mark(&t, 'R', 1, 2000);
    rec_sample("before-close", &t.a.s);
    sess_close(&t.a.s, 10000);
    tree_watch(&t, t.a.s.t_close_start, 3000, 1, "after-close");
    return tree_end(&t);
}

/* ---------- jobs ---------- */

static void rec_job_env(void)
{
    BOOL in_job = FALSE, ok = IsProcessInJob(GetCurrentProcess(), NULL, &in_job);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    BOOL q;

    memset(&li, 0, sizeof li);
    q = in_job && QueryInformationJobObject(NULL, JobObjectExtendedLimitInformation, &li, sizeof li, NULL);
    rec_begin("job-env");
    rec_bool("in_job_ok", ok);
    rec_bool("in_job", in_job);
    rec_bool("query_ok", q);
    if (q)
        rec_hex("limit_flags", li.BasicLimitInformation.LimitFlags);
    rec_end();
}

static HANDLE make_job(int kill)
{
    HANDLE j = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li, back;
    BOOL set = FALSE, got = FALSE;

    memset(&li, 0, sizeof li);
    memset(&back, 0, sizeof back);
    if (j && kill) {
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        set = SetInformationJobObject(j, JobObjectExtendedLimitInformation, &li, sizeof li);
    }
    if (j)
        got = QueryInformationJobObject(j, JobObjectExtendedLimitInformation, &back, sizeof back, NULL);
    rec_begin("job-made");
    rec_bool("ok", j != NULL);
    rec_bool("kill_on_close", kill);
    rec_bool("set_ok", set);
    rec_bool("read_ok", got);
    rec_hex("limit_flags_read", back.BasicLimitInformation.LimitFlags);
    rec_end();
    return j;
}

static void rec_membership(HANDLE job, watch_t *w, int nw, const char *label)
{
    int i;
    char k[48];

    rec_begin("job-membership");
    rec_str("label", label);
    for (i = 0; i < nw; i++) {
        BOOL in = FALSE, ok;
        if (!w[i].p || !w[i].p->h)
            continue;
        ok = IsProcessInJob(w[i].p->h, job, &in);
        snprintf(k, sizeof k, "%s_in_job", w[i].name);
        if (ok)
            rec_bool(k, in);
        else
            rec_null(k);
        ok = IsProcessInJob(w[i].p->h, NULL, &in);
        snprintf(k, sizeof k, "%s_in_any_job", w[i].name);
        if (ok)
            rec_bool(k, in);
        else
            rec_null(k);
    }
    rec_end();
}

/* job-client-keep|rel: the client alone is put in the job (created suspended, assigned, resumed);
 * its descendant inherits the job. Then the only handle to the job, held here, is closed. */
static int arm_job_client(const char *arm)
{
    tree_t t;
    int rel = strstr(arm, "-rel") != NULL;
    HANDLE job;
    BOOL assigned;
    DWORD aerr;
    watch_t w[TREE_NROLES + 1];
    int n;
    LONG64 t0;

    memset(&t, 0, sizeof t);
    if (rel && !g_api.release)
        return unsupported("no release function");
    rec_job_env();
    job = make_job(1);
    if (!job || !tree_start(&t, "kids=D", CREATE_SUSPENDED)) {
        if (job)
            CloseHandle(job);
        tree_end(&t);
        return ST_SETUP_FAILED;
    }
    assigned = AssignProcessToJobObject(job, t.a.s.pi.hProcess);
    aerr = assigned ? 0 : GetLastError();
    ResumeThread(t.a.s.pi.hThread);
    CloseHandle(t.a.s.pi.hThread);
    t.a.s.pi.hThread = NULL;
    rec_begin("job-assign");
    rec_str("who", "root");
    rec_bool("ok", assigned);
    rec_int("err", aerr);
    rec_end();
    if (!tree_ready(&t, 'R', 10000) || !tree_ready(&t, 'D', 10000)) {
        CloseHandle(job);
        tree_end(&t);
        return ST_SETUP_FAILED;
    }
    n = roles_watch(&t, w);
    rec_membership(job, w, n, "before");
    if (rel)
        tree_release(&t);
    t0 = ticks();
    CloseHandle(job);
    rec_begin("job-closed");
    rec_int("t", t0);
    rec_end();
    tree_watch(&t, t0, 3000, 0, "after-job-close");
    rec_sample("before-close", &t.a.s);
    sess_close(&t.a.s, 10000);
    tree_watch(&t, t.a.s.t_close_start, 3000, 1, "after-close");
    return tree_end(&t);
}

/* job-contain-kill|nokill: a worker created suspended in the job creates the pseudoconsole
 * itself, so the host and the clients start inside the job. Then the job's only handle is
 * closed; with nokill the worker is afterwards told to close its pseudoconsole and exit. */
static int arm_job_contain(const char *arm)
{
    int kill = strcmp(arm, "job-contain-kill") == 0;
    tree_t t;
    HANDLE job, stop;
    char stopname[160], line[RING_DATA + 1];
    WCHAR cmd[2048], wstop[160];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    BOOL started, assigned;
    DWORD aerr = 0;
    unsigned long hostpid = 0;
    proc_t worker, host;
    watch_t w[8];
    int n = 0, i, forced = 0;
    LONG64 t0;

    rec_job_env();
    if (!tree_setup(&t)) {
        tree_destroy(&t);
        return ST_SETUP_FAILED;
    }
    t.a.ring_ok = ring_create(&t.a.rh);
    unique_name(stopname, sizeof stopname, "stop");
    MultiByteToWideChar(CP_UTF8, 0, stopname, -1, wstop, 160);
    stop = CreateEventW(NULL, TRUE, FALSE, wstop);
    job = make_job(kill);
    if (!t.a.ring_ok || !stop || !job) {
        if (job)
            CloseHandle(job);
        if (stop)
            CloseHandle(stop);
        ring_destroy(&t.a.rh);
        tree_destroy(&t);
        return ST_SETUP_FAILED;
    }
    swprintf(cmd, 2048, L"\"%ls\" jobworker ring=%hs cmd=%hs stop=%hs dll=%hs showhide_abi=%hs", g_self_exe,
             t.a.rh.name, t.name, stopname, arg("dll", ""), arg("showhide_abi", ""));
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    started = CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    if (!started) {
        rec_begin("error");
        rec_str("what", "worker did not start");
        rec_int("err", GetLastError());
        rec_end();
        CloseHandle(job);
        CloseHandle(stop);
        ring_destroy(&t.a.rh);
        tree_destroy(&t);
        return ST_SETUP_FAILED;
    }
    assigned = AssignProcessToJobObject(job, pi.hProcess);
    aerr = assigned ? 0 : GetLastError();
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    proc_adopt(&worker, pi.hProcess, pi.dwProcessId);
    rec_begin("job-assign");
    rec_str("who", "worker");
    rec_bool("ok", assigned);
    rec_int("err", aerr);
    rec_end();
    memset(&host, 0, sizeof host);
    if (ring_wait(&t.a.rh, "W ready", 1, 15000) && ring_find_last(&t.a.rh, "W ready", line, sizeof line))
        sscanf(line, "W ready host=%lu", &hostpid);
    if (hostpid)
        proc_open(&host, (DWORD)hostpid);
    tree_ready(&t, 'R', 10000);
    tree_ready(&t, 'D', 10000);
    w[n].name = "worker", w[n].p = &worker, n++;
    w[n].name = "host", w[n].p = &host, n++;
    w[n].name = "root", w[n].p = &t.p[0], n++;
    w[n].name = "desc", w[n].p = &t.p[1], n++;
    rec_membership(job, w, n, "before");
    t0 = ticks();
    CloseHandle(job);
    rec_begin("job-closed");
    rec_int("t", t0);
    rec_end();
    watch(NULL, w, n, t0, 3000, 1, "after-job-close");
    t0 = ticks();
    SetEvent(stop);
    watch(NULL, w, n, t0, 8000, 1, "after-stop");
    for (i = 0; i < n; i++)
        if (w[i].p->h && proc_state(w[i].p, 0, NULL) == PS_LIVE) {
            TerminateProcess(w[i].p->h, 98);
            WaitForSingleObject(w[i].p->h, 2000);
            forced++;
        }
    rec_begin("tree-end");
    rec_int("forced", forced);
    rec_end();
    proc_close(&worker);
    proc_close(&host);
    CloseHandle(stop);
    ring_export(&t.a.rh);
    ring_destroy(&t.a.rh);
    tree_destroy(&t);
    return ST_OK;
}

/* conprobe jobworker ring=NAME cmd=NAME stop=NAME [dll=PATH showhide_abi=...]
 * Creates a pseudoconsole and starts the tree root (with a descendant) in it, reports the host's
 * process id, drains the output, and on the stop event closes the pseudoconsole and exits 0. */
int run_jobworker(void)
{
    ring_host rh;
    session s;
    sess_opts o;
    char args[400];
    WCHAR w[160];
    HANDLE stop;
    DWORD r;

    rec_set_output(NULL);
    if (!ring_attach_writer(&rh, arg("ring", "")))
        return 2;
    if (!api_load()) {
        ring_emit(&rh, 4, "W failed api");
        return 3;
    }
    MultiByteToWideChar(CP_UTF8, 0, arg("stop", ""), -1, w, 160);
    stop = OpenEventW(SYNCHRONIZE, FALSE, w);
    sess_default_opts(&o);
    snprintf(args, sizeof args, "tree cmd=%s kids=D", arg("cmd", ""));
    if (!sess_open(&s, &o) || !sess_spawn(&s, args, &rh, NULL, 1, FALSE)) {
        ring_emit(&rh, 4, "W failed hr=0x%08lx", (unsigned long)s.create_hr);
        return 3;
    }
    ring_emit(&rh, 4, "W ready host=%lu child=%lu", (unsigned long)s.host.pid, (unsigned long)s.pi.dwProcessId);
    r = stop ? WaitForSingleObject(stop, 60000) : WAIT_FAILED;
    ring_emit(&rh, 4, "W stop wait=%lu", (unsigned long)r);
    sess_close(&s, 10000);
    sess_wait_eof(&s, 5000);
    ring_emit(&rh, 4, "W closed eof=%d", s.eof);
    sess_end(&s);
    ring_emit(&rh, 4, "W exit");
    return 0;
}

int probe_tree(const char *arm)
{
    if (strncmp(arm, "grp-", 4) == 0)
        return arm_groups(arm);
    if (strncmp(arm, "job-client", 10) == 0)
        return arm_job_client(arm);
    if (strncmp(arm, "job-contain", 11) == 0)
        return arm_job_contain(arm);
    return arm_life(arm);
}

/* Shared by the process-tree and nested-pseudoconsole probes (probes_tree.c, probes_nest.c). */
#ifndef CONPROBE_TREE_HOST_H
#define CONPROBE_TREE_HOST_H

#include "common.h"

#include "../common/tree.h"

typedef struct {
    arm_t a;
    HANDLE map;
    tree_cmds *tc;
    HANDLE ev[TREE_NROLES];
    char name[160];
    proc_t p[TREE_NROLES];
    PROCESS_INFORMATION extra[TREE_NROLES]; /* N and A: started here */
} tree_t;

typedef struct {
    const char *name;
    proc_t *p;
} watch_t;

/* The command mapping and the role events (records tree-setup). */
int tree_setup(tree_t *t);
void tree_destroy(tree_t *t);
/* Sends a command; with wait_ms, waits for the process's "done" record. Returns 1 if seen. */
int tree_cmd(tree_t *t, char role, LONG cmd, LONG a, LONG b, LONG c, DWORD wait_ms);
/* Waits for role's "READY role=X pid=N" record and opens its process. */
int tree_ready(tree_t *t, char role, DWORD timeout_ms);
/* Polls every 1 ms from t0 until deadline_ms (or, with until_all, until every process has exited
 * and EOF is seen when s is given), recording when each exit and EOF was first observed. */
void watch(session *s, watch_t *w, int nw, LONG64 t0, DWORD deadline_ms, int until_all, const char *label);
/* Waits up to wait_ms for <<M-role-n>> in the session's output; records mark-out. */
void check_mark(tree_t *t, char role, int n, DWORD wait_ms);
void tree_release(tree_t *t);

#endif

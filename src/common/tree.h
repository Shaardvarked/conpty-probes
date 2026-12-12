/* tree: commands from the host to the processes of a process-tree arm (conchild mode "tree").
 *
 * The host creates a named mapping NAME holding one slot per role and one auto-reset event
 * NAME-R per role letter R. To command a role it fills the slot's cmd, a, b and c, increments
 * seq and sets the event; the process reads the slot, acts, and records "done role=R seq=N"
 * in the record ring before anything else it records for that command. Roles: R the root
 * client, D a descendant in the root's process group, G a descendant in its own group, N a client
 * started later through the same pseudoconsole, A a process from outside that attaches.
 */
#ifndef CONPROBE_TREE_H
#define CONPROBE_TREE_H

#include <windows.h>
#include <string.h>

#define TREE_ROLES "RDGNA"
#define TREE_NROLES 5

enum {
    TC_NONE = 0,
    TC_EXIT,     /* exit with code a */
    TC_DETACH,   /* FreeConsole, stay alive */
    TC_MEMBERS,  /* record GetConsoleProcessList */
    TC_GEN,      /* GenerateConsoleCtrlEvent(a, b); c: the target role letter, for the record */
    TC_REATTACH, /* FreeConsole, AttachConsole(b, or the parent when 0); a=1: install the handler again */
    TC_MARK,     /* write <<M-R-a>> to the console output */
    TC_SPAWN,    /* the root starts role letter a (a descendant in its group) */
    /* the nested-pseudoconsole relay (conprobe relay), role R */
    TC_R_CHECK = 20, /* check the outer terminal: modes, a visible marker, a cursor request; a: label */
    TC_R_START,      /* start inner session a with innermost client kind b (0 tree reader, 1 tree, 2 watch) */
    TC_R_CLOSE,      /* ClosePseudoConsole on the inner session */
    TC_R_RELEASE     /* ReleasePseudoConsole on the inner session */
};

typedef struct {
    volatile LONG cmd, a, b, c, seq;
} tree_slot;

typedef struct {
    tree_slot slot[TREE_NROLES];
} tree_cmds;

static __inline int tree_role_index(char r)
{
    const char *p = strchr(TREE_ROLES, r);
    return p && r ? (int)(p - TREE_ROLES) : -1;
}

#endif

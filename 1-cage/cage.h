/* cage.h - run a program you do not trust, and decide afterwards.
 *
 *   cage.c      the command, and the parent process that watches
 *   room.c      builds the small world the program lives in, then starts it
 *   gate.c      system calls: which are let through, stopped, or answered by us
 *   changes.c   what did it do to the files, and shall we keep that?
 */
#ifndef CAGE_H
#define CAGE_H
#include <sys/types.h>

#define MAX_LIST 16

typedef struct {
    const char *project;             /* the directory it may work in. It sees a copy-on-write view of it. */
    const char *hide[MAX_LIST]; int nhide;           /* files in there that it must not see */
    struct { unsigned ip; unsigned short port; const char *text; } allow[MAX_LIST]; int nallow;   /* network */
    int seconds, megabytes, processes;
    int watch;                       /* also report every file it opens */
    char **command;
    uid_t uid; gid_t gid;            /* who you are, outside and inside */
} settings;

void stop(const char *what);         /* print the reason (errno) and exit */

/* room.c: runs as process 1 of the new world, and never returns */
void room_enter(const settings *s, int to_parent);

/* gate.c */
int  gate_install(int watch);        /* in the child: returns the file descriptor where questions arrive */
void gate_answer(const settings *s, int questions);      /* in the parent: answer one */
void gate_report(void);

/* changes.c: `upper` holds everything the program wrote */
int  changes_list(int upper, int project);               /* prints them, returns how many */
int  changes_apply(int upper, int project);              /* 0 = all done */

/* Pass an open file to another process through a socket. */
void send_fd(int sock, int fd);
int  receive_fd(int sock);
#endif

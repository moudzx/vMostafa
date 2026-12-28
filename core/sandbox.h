/* If a guest ever breaks out into its VM process, it should not get far. */
#ifndef SANDBOX_H
#define SANDBOX_H

/* Call it before the first thread. From then on, this process cannot start
 * programs or get new rights, and has only the system calls that it needs.
 * Returns -1 after an error. */
int  sandbox_enter(void);
/* If root has started this VM, give up his rights. Call it when all files are
 * open. */
void sandbox_drop_root(void);

#endif

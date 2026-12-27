/* Controls a VM that runs in the background. See control.c. */
#ifndef CONTROL_H
#define CONTROL_H

#include "vm.h"

/* The files in the folder of a VM. The vmm command uses them too. */
#define CONTROL_CONFIG   "config.json"   /* written by the vmm command    */
#define CONTROL_SOCKET   "control"       /* accepts commands              */
#define CONTROL_LOCK     "lock"          /* locked while the VM runs      */
#define CONTROL_CONSOLE  "console.log"   /* what the guest printed        */
#define CONTROL_RESULT   "result.json"   /* how the VM ended              */

/* First: takes the lock. "keep" continues the console file of before. */
int  control_open(const char *folder, bool keep);
int  control_start(struct vm *vm);       /* accept commands from now on   */
void control_finish(int result);         /* write down how the VM ended   */
void control_destroy(void);
bool control_is_active(void);
void control_console_output(const void *data, size_t size);

#endif

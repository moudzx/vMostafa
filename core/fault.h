/*
 * For tests only: break something at one exact point of a migration. In the
 * normal program, these are empty. "make" builds build/faults/vmostafa-run with
 * them. See fault.c.
 */
#ifndef FAULT_H
#define FAULT_H

#ifdef VMM_FAULTS
#include <stdbool.h>
#include <stddef.h>
void fault_role(const char *role);           /* "source" or "destination" */
void fault_point(const char *point, int fd);
bool fault_lie(const char *about);           /* pretend something wrong */
void fault_witness(const void *data, size_t size);
#else
#define fault_role(role)            ((void)0)
#define fault_point(point, fd)      ((void)0)
#define fault_lie(about)            false
#define fault_witness(data, size)   ((void)0)
#endif

#endif

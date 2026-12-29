/*
 * What the dashboard can do: it runs the normal commands of vmm, each in a
 * process of its own. So it never has to wait for one of them, and a page can
 * never do more than somebody at the terminal. See jobs.c.
 */
#ifndef JOBS_H
#define JOBS_H

#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#define MOST_JOBS     16
#define MOST_CONSOLES 4
#define JOB_FDS       (MOST_JOBS + MOST_CONSOLES)

long long jobs_now_ms(void);

/* This program again, with other words, until it ends. "quiet": only errors
 * are printed. */
int      jobs_run(const char *const *words, bool quiet);
int      jobs_run_silent(const char *const *words);

/*
 * Orders. "body" is JSON from the page, so it is hostile. Returns the number
 * of the job, or 0 and why it is not possible.
 */
unsigned jobs_order(const char *body, const char **why);
/* Returns false while it runs. The caller frees the text. */
bool     jobs_result(unsigned id, int *code, char **text);
void     jobs_print(FILE *f);            /* all of them, as JSON */

/* Questions: "vmostafa list" and others that only look, asked again and again. */
struct question_job {
    int       pid, fd;                   /* pid 0: it does not run */
    long long started_ms, answered_ms;   /* 0: never */
    bool      failed;                    /* the last time */
    char     *text;                      /* the last good answer, or NULL */
};
void     jobs_ask(struct question_job *q, const char *const *words);
void     jobs_check(struct question_job *q);

/* Consoles of VMs */
unsigned console_start(const char *body, const char **why);
bool     console_send(unsigned id, const char *text, size_t size);
bool     console_end(unsigned id);
/* What came after "from". Returns NULL if there is no such console. */
const char *console_read(unsigned id, unsigned long long from, size_t *size,
                         unsigned long long *next, bool *ended);

/* For the main loop: what to wait for, and what to do afterwards. */
unsigned jobs_poll(struct pollfd *fds);
void     jobs_work(void);
void     jobs_end(void);

/* Is there a simulated host with this name? */
bool     jobs_host_exists(const char *name);
/* What is wrong with this plan for a lab, or what it would do, as JSON */
void     jobs_print_setup(FILE *f, const char *body);
/* Files that the page can choose from */
void     jobs_print_files(FILE *f);

#endif

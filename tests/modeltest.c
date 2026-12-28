/*
 * For ml/train.py: reads signals, one estimate per line, and prints what the C
 * code says. The last number is the time of one estimate in microseconds.
 *
 *   modeltest MODEL
 *
 * With --damage, it damages the model in many ways, and reads each of them.
 * None may crash it, and the checksum has to refuse all of them.
 */
#define _GNU_SOURCE
#include "detect.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static double now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e6 + (double)t.tv_nsec / 1e3;
}

static int damage(const char *path)
{
    char other[] = "/tmp/model.XXXXXX";
    int fd = mkstemp(other);
    FILE *f = fopen(path, "re"), *g = fd < 0 ? NULL : fdopen(fd, "w+");
    if (!f || !g)
        return 1;
    static char data[8 << 20];
    size_t size = fread(data, 1, sizeof data, f);
    unsigned accepted = 0, tries = 300;
    for (unsigned i = 0; i < tries; i++) {
        size_t at = (size_t)random() % size, n = size;
        char old = data[at];
        if (i % 3 == 0)
            n = at;                          /* it ends too early */
        else
            data[at] ^= (char)(1 << random() % 7);
        rewind(g);
        if (ftruncate(fileno(g), 0) < 0 || fwrite(data, 1, n, g) != n ||
            fflush(g) != 0)
            return 1;
        data[at] = old;
        struct model *m = model_read(other);
        accepted += m != NULL;
        model_free(m);
    }
    fclose(f);
    fclose(g);
    unlink(other);
    printf("%u of %u damaged models were accepted\n", accepted, tries);
    return accepted != 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[2], "--damage") == 0)
        return damage(argv[1]);
    struct model *m = argc == 2 ? model_read(argv[1]) : NULL;
    double x[SIGNALS], spent = 0;
    unsigned long n = 0;
    if (!m) {
        fprintf(stderr, "modeltest: this is not a model\n");
        return 1;
    }
    for (;;) {
        for (unsigned i = 0; i < SIGNALS; i++)
            if (scanf("%lf", &x[i]) != 1) {
                printf("%f\n", spent / (double)(n ? n : 1));
                model_free(m);
                return 0;
            }
        double start = now_us(), y = model_estimate(m, x);
        spent += now_us() - start;
        printf("%.17g\n", y);
        n++;
    }
}

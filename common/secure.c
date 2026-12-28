/* See secure.h. */
#define _GNU_SOURCE
#include "secure.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define KEY_BYTES 32
#define PIECE     65536
#define SUITE     "TLS_AES_128_GCM_SHA256"
static const unsigned char suite_id[] = { 0x13, 0x01 };
static const unsigned char who[] = "vmm cluster";

struct secure {
    SSL          *ssl;
    int           fd;
    unsigned char key[KEY_BYTES];
};
static SSL_CTX       *context;
static pthread_once_t once = PTHREAD_ONCE_INIT;

/* ---- The key ------------------------------------------------------------- */

static SSL_SESSION *session_of(SSL *ssl)
{
    const struct secure *s = SSL_get_app_data(ssl);
    const SSL_CIPHER *cipher = SSL_CIPHER_find(ssl, suite_id);
    SSL_SESSION *session = SSL_SESSION_new();
    if (session && cipher && s &&
        SSL_SESSION_set1_master_key(session, s->key, KEY_BYTES) &&
        SSL_SESSION_set_cipher(session, cipher) &&
        SSL_SESSION_set_protocol_version(session, TLS1_3_VERSION))
        return session;
    SSL_SESSION_free(session);
    return NULL;
}

static int on_client(SSL *ssl, const EVP_MD *md, const unsigned char **id,
                     size_t *id_size, SSL_SESSION **session)
{
    (void)md;
    *id = who;
    *id_size = sizeof who - 1;
    *session = session_of(ssl);
    return *session != NULL;
}

static int on_server(SSL *ssl, const unsigned char *id, size_t id_size,
                     SSL_SESSION **session)
{
    *session = NULL;
    if (id_size != sizeof who - 1 || memcmp(id, who, id_size) != 0)
        return 1;                            /* unknown, so no connection */
    *session = session_of(ssl);
    return *session != NULL;
}

static void make_context(void)
{
    /* The settings of the computer should not change what we do. */
    OPENSSL_init_ssl(OPENSSL_INIT_NO_LOAD_CONFIG, NULL);
    SSL_CTX *c = SSL_CTX_new(TLS_method());
    if (!c)
        return;
    if (!SSL_CTX_set_min_proto_version(c, TLS1_3_VERSION) ||
        !SSL_CTX_set_max_proto_version(c, TLS1_3_VERSION) ||
        !SSL_CTX_set_ciphersuites(c, SUITE) ||
        !SSL_CTX_set1_groups_list(c, "X25519") ||
        !SSL_CTX_set_num_tickets(c, 0)) {
        SSL_CTX_free(c);
        return;
    }
    SSL_CTX_set_session_cache_mode(c, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_mode(c, SSL_MODE_ENABLE_PARTIAL_WRITE |
                        SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER |
                        SSL_MODE_RELEASE_BUFFERS);
    SSL_CTX_set_psk_use_session_callback(c, on_client);
    SSL_CTX_set_psk_find_session_callback(c, on_server);
    context = c;
}

struct secure *secure_new(int fd, const char *key, bool server)
{
    struct secure *s = calloc(1, sizeof *s);
    pthread_once(&once, make_context);
    if (!s || !context || strlen(key) != 2 * KEY_BYTES)
        goto failed;
    for (unsigned i = 0; i < KEY_BYTES; i++) {
        char digits[3] = { key[2 * i], key[2 * i + 1], '\0' }, *end;
        s->key[i] = (unsigned char)strtoul(digits, &end, 16);
        if (*end)
            goto failed;
    }
    s->fd = fd;
    s->ssl = SSL_new(context);
    if (!s->ssl || !SSL_set_fd(s->ssl, fd))
        goto failed;
    SSL_set_app_data(s->ssl, s);
    if (server)
        SSL_set_accept_state(s->ssl);
    else
        SSL_set_connect_state(s->ssl);
    /* A server without our key could offer a certificate. Accept none. */
    if (!server)
        SSL_set_verify(s->ssl, SSL_VERIFY_PEER, NULL);
    return s;
failed:
    secure_free(s);
    return NULL;
}

void secure_free(struct secure *s)
{
    if (!s)
        return;
    SSL_free(s->ssl);
    OPENSSL_cleanse(s->key, sizeof s->key);
    free(s);
}

/* ---- Reading and writing ------------------------------------------------- */

/* OpenSSL writes to the socket in a way that ends the program if the other
 * side is gone. This holds that signal back, for this thread only. */
struct guard { sigset_t old; bool was_waiting; };

static void guard_begin(struct guard *g)
{
    sigset_t pipe_only, waiting;
    sigemptyset(&pipe_only);
    sigaddset(&pipe_only, SIGPIPE);
    sigpending(&waiting);
    g->was_waiting = sigismember(&waiting, SIGPIPE) == 1;
    pthread_sigmask(SIG_BLOCK, &pipe_only, &g->old);
    ERR_clear_error();
    errno = 0;
}

static void guard_end(const struct guard *g)
{
    int saved = errno;
    sigset_t pipe_only;
    sigemptyset(&pipe_only);
    sigaddset(&pipe_only, SIGPIPE);
    if (!g->was_waiting)
        while (sigtimedwait(&pipe_only, NULL, &(struct timespec){ 0, 0 }) < 0 &&
               errno == EINTR)
            ;
    pthread_sigmask(SIG_SETMASK, &g->old, NULL);
    errno = saved;
}

/* 1: it worked. 0: later. -1: never. */
static int outcome(struct secure *s, int result)
{
    if (result > 0)
        return 1;
    int error = SSL_get_error(s->ssl, result);
    return error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE ? 0
                                                                         : -1;
}

int secure_handshake(struct secure *s)
{
    struct guard g;
    guard_begin(&g);
    int result = outcome(s, SSL_do_handshake(s->ssl));
    /* Never without the key, whatever else OpenSSL may offer one day. */
    if (result == 1 && !SSL_session_reused(s->ssl))
        result = -1;
    guard_end(&g);
    return result;
}

ssize_t secure_read(struct secure *s, void *data, size_t size)
{
    struct guard g;
    guard_begin(&g);
    int n = SSL_read(s->ssl, data, size > PIECE ? PIECE : (int)size);
    ssize_t result = n;
    if (n <= 0)
        result = SSL_get_error(s->ssl, n) == SSL_ERROR_ZERO_RETURN ? 0
                 : outcome(s, n) == 0 ? -2 : -1;
    guard_end(&g);
    return result;
}

bool secure_write(struct secure *s, const void *data, size_t size)
{
    const char *p = data;
    struct guard g;
    guard_begin(&g);
    while (size > 0) {
        int n = SSL_write(s->ssl, p, size > PIECE ? PIECE : (int)size);
        if (n <= 0)
            break;                           /* or it waited for too long */
        p += n;
        size -= (size_t)n;
    }
    guard_end(&g);
    return size == 0;
}

bool secure_read_line(struct secure *s, char *line, size_t size)
{
    size_t used = 0;
    while (used + 1 < size) {
        ssize_t n = secure_read(s, line + used, size - used - 1);
        if (n <= 0)
            return false;
        char *end = memchr(line + used, '\n', (size_t)n);
        used += (size_t)n;
        if (end) {
            *end = '\0';
            return true;
        }
    }
    return false;
}

/* ---- A normal socket for the others -------------------------------------- */

struct carrier { struct secure *s; int local; };

/* Data on its way in one direction */
struct load { char data[PIECE]; size_t from, to; bool end; };

static void carry(struct secure *s, int local)
{
    struct load *out = calloc(1, sizeof *out), *in = calloc(1, sizeof *in);
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    fcntl(s->fd, F_SETFL, fcntl(s->fd, F_GETFL) | O_NONBLOCK);
    fcntl(local, F_SETFL, fcntl(local, F_GETFL) | O_NONBLOCK);
    while (out && in) {
        bool moved = false, writing = false;
        /* From our program to the other host */
        if (out->from == out->to && !out->end) {
            ssize_t n = recv(local, out->data, PIECE, 0);
            if (n > 0) {
                out->from = 0;
                out->to = (size_t)n;
                moved = true;
            } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
                out->end = true;
            }
        }
        if (out->from < out->to) {
            ERR_clear_error();
            int n = SSL_write(s->ssl, out->data + out->from,
                              (int)(out->to - out->from));
            int result = outcome(s, n);
            if (result < 0)
                break;
            if (result > 0) {
                out->from += (size_t)n;
                moved = true;
            } else {
                writing = true;
            }
        }
        if (out->end && out->from == out->to)
            break;                           /* our program has closed it */
        /* And back */
        if (in->from == in->to && !in->end) {
            ERR_clear_error();
            int n = SSL_read(s->ssl, in->data, PIECE);
            int result = outcome(s, n);
            if (result > 0) {
                in->from = 0;
                in->to = (size_t)n;
                moved = true;
            } else if (result < 0) {
                in->end = true;
            }
        }
        if (in->from < in->to) {
            ssize_t n = send(local, in->data + in->from, in->to - in->from,
                             MSG_NOSIGNAL);
            if (n > 0) {
                in->from += (size_t)n;
                moved = true;
            } else if (errno != EAGAIN && errno != EINTR) {
                break;
            }
        }
        if (in->end && in->from == in->to)
            break;                           /* the other host has */
        if (moved)
            continue;
        struct pollfd fds[2] = {
            { .fd = s->fd, .events = (short)((in->from == in->to ? POLLIN : 0) |
                                             (writing ? POLLOUT : 0)) },
            { .fd = local, .events = (short)((out->from == out->to ? POLLIN : 0)
                                     | (in->from < in->to ? POLLOUT : 0)) },
        };
        int n = poll(fds, 2, -1);
        /* If one side is gone, poll never waits. Then the other one may need a
         * moment to take the rest. */
        if (n > 0 && !((fds[0].revents & fds[0].events) |
                       (fds[1].revents & fds[1].events)))
            nanosleep(&(struct timespec){ .tv_nsec = 1000000 }, NULL);
    }
    free(out);
    free(in);
    SSL_shutdown(s->ssl);                    /* "this was really the end" */
    int fd = s->fd;
    secure_free(s);
    close(fd);
    close(local);
}

static void *carry_thread(void *argument)
{
    struct carrier c = *(struct carrier *)argument;
    free(argument);
    carry(c.s, c.local);
    return NULL;
}

int secure_socket(struct secure *s, bool process)
{
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0)
        return -1;
    if (process) {
        pid_t child = fork();
        if (child == 0) {
            /* Nothing else of our parent may stay open because of us. */
            int low = s->fd < pair[1] ? s->fd : pair[1];
            int high = s->fd < pair[1] ? pair[1] : s->fd;
            if (low > 3)
                close_range(3, (unsigned)low - 1, 0);
            if (high > low + 1)
                close_range((unsigned)low + 1, (unsigned)high - 1, 0);
            close_range((unsigned)high + 1, ~0u, 0);
            carry(s, pair[1]);
            _exit(0);
        }
        if (child > 0) {
            close(pair[1]);
            close(s->fd);
            secure_free(s);
            return pair[0];
        }
    } else {
        struct carrier *c = malloc(sizeof *c);
        pthread_t thread;
        if (c) {
            *c = (struct carrier){ s, pair[1] };
            if (pthread_create(&thread, NULL, carry_thread, c) == 0) {
                pthread_detach(thread);
                return pair[0];
            }
        }
        free(c);
    }
    close(pair[0]);
    close(pair[1]);
    return -1;
}

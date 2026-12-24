/*
 * main.c - startup, logging and signal handling
 */
#include "datarouter.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <unistd.h>

struct dr_state g;

void dr_log(const char *fmt, ...)
{
    /* Eine Sperre, damit sich Zeilen aus mehreren Threads nicht mischen. */
    static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
    char ts[32];
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmv);

    pthread_mutex_lock(&log_lock);
    fprintf(stderr, "%s datarouter: ", ts);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
    pthread_mutex_unlock(&log_lock);
}

uint64_t dr_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000);
}

uint64_t packet_new_id(void)
{
    pthread_mutex_lock(&g.id_lock);
    if (g.packet_counter == 0) {
        g.packet_counter = ((uint64_t)time(NULL) << 20) ^
                           ((uint64_t)getpid() << 8) ^
                           (uint64_t)(uintptr_t)&g;
    }
    g.packet_counter++;
    uint32_t rid = g.cfg.router_id ? g.cfg.router_id : 1;
    uint64_t id = ((uint64_t)rid << 32) | (g.packet_counter & 0xffffffffull);
    pthread_mutex_unlock(&g.id_lock);
    return id ? id : 1;
}

void state_init(void)
{
    memset(&g, 0, sizeof(g));
    pthread_mutex_init(&g.cfg_lock, NULL);
    pthread_mutex_init(&g.peer_lock, NULL);
    pthread_mutex_init(&g.route_lock, NULL);
    pthread_mutex_init(&g.cache_lock, NULL);
    pthread_mutex_init(&g.stats_lock, NULL);
    pthread_mutex_init(&g.id_lock, NULL);
    pthread_mutex_init(&g.monitor_lock, NULL);
    g.udp_fd = -1;
    g.tcp_fd = -1;
    g.inject_fd = -1;
    g.deliver_fd = -1;
    g.running = 0;
    g.stats.started = time(NULL);
    config_defaults();
}

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
    g.running = 0;
}

static uint32_t random_router_id(void)
{
    uint32_t id = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, &id, sizeof(id));
        (void)n;
        close(fd);
    }
    if (id == 0)
        id = (uint32_t)time(NULL) ^ ((uint32_t)getpid() << 16) ^
             (uint32_t)(uintptr_t)&id;
    if (id == 0)
        id = 1;
    return id;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "usage: %s [-c config] [-d] [-h]\n"
            "  -c config   configuration file (default datarouter.conf)\n"
            "  -d          daemonize\n"
            "  -h          this help\n", argv0);
}

int main(int argc, char **argv)
{
    const char *config = "datarouter.conf";
    int daemonize = 0;
    int opt;

    while ((opt = getopt(argc, argv, "c:dh")) != -1) {
        switch (opt) {
        case 'c': config = optarg; break;
        case 'd': daemonize = 1; break;
        case 'h': usage(argv[0]); return 0;
        default: usage(argv[0]); return 1;
        }
    }

    state_init();

    if (config_load(config) == 0)
        dr_log("configuration loaded from %s", config);
    else
        dr_log("no configuration file, using built-in defaults");

    if (g.cfg.router_id == 0) {
        g.cfg.router_id = random_router_id();
        dr_log("generated router-id %u, saving configuration",
               g.cfg.router_id);
        config_save();
    }

    if (daemonize && daemon(1, 0) != 0) {
        dr_log("daemonize failed: %s", strerror(errno));
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    g.running = 1;
    net_start();

    dr_log("started: hostname=%s router-id=%u", g.cfg.hostname, g.cfg.router_id);

    while (g.running && !g_stop)
        sleep(1);

    dr_log("shutting down");
    net_shutdown();
    return 0;
}

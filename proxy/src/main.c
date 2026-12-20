#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "logger.h"
#include "proxy.h"

static void usage(const char *prog) {
    printf(
        "Usage: %s [options]\n\n"
        "  -p, --port PORT              listening port (default 8080)\n"
        "  -t, --max-client-threads N   client thread pool size (default 4)\n"
        "  -q, --queue-size N           max waiting client sessions, 503 when full (default 1024)\n"
        "  -i, --cache-initial-size S   initial cache size, suffixes K/M/G (default 1M)\n"
        "  -m, --cache-max-size S       max cache size, suffixes K/M/G (default 10M)\n"
        "  -l, --cache-ttl SEC          cache entry lifetime in seconds (default 5)\n"
        "  -L, --log-level LEVEL        ERROR|WARN|NOTICE|LOG|DEBUG (default LOG)\n"
        "  -h, --help                   show this help\n",
        prog);
}

static int parse_int(const char *s, long lo, long hi, long *out) {
    char *end;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (end == s || *end || errno || v < lo || v > hi)
        return -1;
    *out = v;
    return 0;
}

static int parse_size(const char *s, size_t *out) {
    char *end;
    if (*s < '0' || *s > '9')
        return -1;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10), mul = 1;
    if (errno)
        return -1;
    switch (*end) {
    case 'k':
    case 'K':
        mul = 1ULL << 10;
        end++;
        break;
    case 'm':
    case 'M':
        mul = 1ULL << 20;
        end++;
        break;
    case 'g':
    case 'G':
        mul = 1ULL << 30;
        end++;
        break;
    default:
        break;
    }
    if (*end || v == 0 || v > (unsigned long long)SIZE_MAX / mul)
        return -1;
    *out = (size_t)(v * mul);
    return 0;
}

int main(int argc, char **argv) {
    proxy_config_t cfg = {8080, 4, 1024, 1u << 20, 10u << 20, 5};
    log_level_t level = L_LOG;
    static const struct option opts[] = {{"port", required_argument, 0, 'p'},
                                         {"max-client-threads", required_argument, 0, 't'},
                                         {"queue-size", required_argument, 0, 'q'},
                                         {"cache-initial-size", required_argument, 0, 'i'},
                                         {"cache-max-size", required_argument, 0, 'm'},
                                         {"cache-ttl", required_argument, 0, 'l'},
                                         {"log-level", required_argument, 0, 'L'},
                                         {"help", no_argument, 0, 'h'},
                                         {0, 0, 0, 0}};

    int c;
    long v;
    while ((c = getopt_long(argc, argv, "p:t:q:i:m:l:L:h", opts, NULL)) != -1) {
        int bad = 0;
        switch (c) {
        case 'p':
            bad = parse_int(optarg, 1, 65535, &v);
            cfg.port = (int)v;
            break;
        case 't':
            bad = parse_int(optarg, 1, 4096, &v);
            cfg.threads = (int)v;
            break;
        case 'q':
            bad = parse_int(optarg, 1, 1000000, &v);
            cfg.queue_size = (size_t)v;
            break;
        case 'l':
            bad = parse_int(optarg, 1, INT_MAX, &v);
            cfg.cache_ttl = (int)v;
            break;
        case 'i':
            bad = parse_size(optarg, &cfg.cache_initial);
            break;
        case 'm':
            bad = parse_size(optarg, &cfg.cache_max);
            break;
        case 'L':
            bad = log_level_parse(optarg, &level);
            break;
        case 'h':
            usage(argv[0]);
            return EXIT_SUCCESS;
        default:
            usage(argv[0]);
            return EXIT_FAILURE;
        }
        if (bad) {
            fprintf(stderr, "Invalid value for option -%c: %s\n", c, optarg);
            return EXIT_FAILURE;
        }
    }
    if (cfg.cache_initial > cfg.cache_max)
        cfg.cache_initial = cfg.cache_max;

    log_init(level);
    return proxy_run(&cfg) == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

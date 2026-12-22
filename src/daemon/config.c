#define _POSIX_C_SOURCE 200809L

#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void cf_config_init_defaults(CfCornersConfig *cfg)
{
    cfg->enabled = CF_CORNERS_DEFAULT_ENABLED;
    cfg->radius = CF_CORNERS_DEFAULT_RADIUS;
    cfg->continuous = CF_CORNERS_DEFAULT_CONTINUOUS;
}

void cf_config_clamp(CfCornersConfig *cfg)
{
    if (cfg->radius < CF_CORNERS_MIN_RADIUS)
        cfg->radius = CF_CORNERS_MIN_RADIUS;
    else if (cfg->radius > CF_CORNERS_MAX_RADIUS)
        cfg->radius = CF_CORNERS_MAX_RADIUS;
}

int cf_config_path(char *buf, unsigned long size)
{
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0] == '/') {
        return snprintf(buf, size, "%s/cutefish/corners.conf", xdg);
    }
    const char *home = getenv("HOME");
    if (!home || !home[0])
        return -1;
    return snprintf(buf, size, "%s/.config/cutefish/corners.conf", home);
}

int cf_socket_path(char *buf, unsigned long size)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (runtime && runtime[0] == '/') {
        return snprintf(buf, size, "%s/cutefish-corners.sock", runtime);
    }
    return snprintf(buf, size, "/tmp/cutefish-corners-%lu.sock", (unsigned long)getuid());
}

static bool mkdir_p(const char *path)
{
    char tmp[1024];
    unsigned long len = strlen(path);
    if (len == 0 || len >= sizeof(tmp))
        return false;
    memcpy(tmp, path, len + 1);

    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
                return false;
            *p = '/';
        }
    }
    return mkdir(tmp, 0755) == 0 || errno == EEXIST;
}

static char *trim(char *s)
{
    while (*s && isspace((unsigned char)*s))
        ++s;
    unsigned long len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1]))
        s[--len] = '\0';
    return s;
}

static bool parse_bool(const char *val, bool fallback)
{
    if (!val || !val[0])
        return fallback;
    if (strcmp(val, "1") == 0 || strcmp(val, "true") == 0 || strcmp(val, "TRUE") == 0 ||
        strcmp(val, "yes") == 0 || strcmp(val, "on") == 0)
        return true;
    if (strcmp(val, "0") == 0 || strcmp(val, "false") == 0 || strcmp(val, "FALSE") == 0 ||
        strcmp(val, "no") == 0 || strcmp(val, "off") == 0)
        return false;
    return fallback;
}

bool cf_config_load(CfCornersConfig *cfg)
{
    cf_config_init_defaults(cfg);

    char path[1024];
    if (cf_config_path(path, sizeof(path)) < 0)
        return false;

    FILE *fp = fopen(path, "r");
    if (!fp)
        return false;

    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char *s = trim(line);
        if (!s[0] || s[0] == '#' || s[0] == ';' || s[0] == '[')
            continue;
        char *eq = strchr(s, '=');
        if (!eq)
            continue;
        *eq = '\0';
        char *key = trim(s);
        char *val = trim(eq + 1);

        if (strcmp(key, "Enabled") == 0 || strcmp(key, "enabled") == 0) {
            cfg->enabled = parse_bool(val, cfg->enabled);
        } else if (strcmp(key, "Radius") == 0 || strcmp(key, "radius") == 0) {
            char *end = NULL;
            double r = strtod(val, &end);
            if (end && end != val)
                cfg->radius = r;
        } else if (strcmp(key, "Continuous") == 0 || strcmp(key, "continuous") == 0) {
            cfg->continuous = parse_bool(val, cfg->continuous);
        }
    }

    fclose(fp);
    cf_config_clamp(cfg);
    return true;
}

bool cf_config_save(const CfCornersConfig *cfg)
{
    char path[1024];
    if (cf_config_path(path, sizeof(path)) < 0)
        return false;

    char dir[1024];
    strncpy(dir, path, sizeof(dir) - 1);
    dir[sizeof(dir) - 1] = '\0';
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        if (!mkdir_p(dir))
            return false;
    }

    char tmp[1088];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
    if (n < 0 || (unsigned long)n >= sizeof(tmp))
        return false;

    FILE *fp = fopen(tmp, "w");
    if (!fp)
        return false;

    CfCornersConfig c = *cfg;
    cf_config_clamp(&c);

    int ok = fprintf(fp,
                     "[Corners]\n"
                     "Enabled=%s\n"
                     "Radius=%.2f\n"
                     "Continuous=%s\n",
                     c.enabled ? "true" : "false",
                     c.radius,
                     c.continuous ? "true" : "false") > 0;
    if (fflush(fp) != 0)
        ok = 0;
    if (fclose(fp) != 0)
        ok = 0;

    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

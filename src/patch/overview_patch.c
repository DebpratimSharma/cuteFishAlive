#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/*
 * Tiny runtime patch for cutefish-compositor's OverviewController::advance().
 *
 * Stock Cutefish unconditionally fades all AlwaysOnTop (2) and AboveDock (8)
 * windows to opacity=0 while Super+Tab (Overview) is active. Because
 * unprivileged Wayland clients cannot stack above AboveDock, cutefish-cornersd
 * disappears during Overview.
 *
 * Instead of modifying /usr/bin/cutefish-compositor on disk (which breaks on
 * Cutefish nightly updates and conflicts with tools like CutePreview), this
 * library patches the single immediate operand in memory (cmp $0x8, %eax ->
 * cmp $0x7f, %eax) after verifying an EXACT unique instruction match.
 *
 * If zero or multiple matches are found (e.g., an incompatible future build),
 * no memory is modified and the compositor starts normally.
 */

#define SELF_LIB_NAME "libcutefish-corners-overview.so"
#define STATUS_FILE_NAME "cutefish-corners-patch.status"

typedef struct {
    int offset; /* Offset from pattern start to immediate byte 0x08 */
    size_t len;
    const uint8_t *bytes;
    const uint8_t *mask;
} SigPattern;

/*
 * Pattern 1: Exact GCC x86-64 output of OverviewController::advance(double):
 *   4c 89 ef             mov    %r13, %rdi
 *   e8 ?? ?? ?? ??       call   layerFor(Window const*)
 *   83 f8 08             cmp    $0x8, %eax         <-- patch 0x08 -> 0x7f
 *   74 ??                je     <insert>
 *   49 83 c4 08          add    $0x8, %r12
 *   4d 39 e6             cmp    %r12, %r14
 *   74 ??                je     <after_loop>
 *   4d 8b 2c 24          mov    (%r12), %r13
 *   4c 89 ef             mov    %r13, %rdi
 *   4c 89 6c 24 ??       mov    %r13, disp(%rsp)
 *   e8 ?? ?? ?? ??       call   layerFor(Window const*)
 *   83 f8 02             cmp    $0x2, %eax
 *   75 ??                jne    <check_abovedock>
 */
static const uint8_t kPat1Bytes[] = {
    0x4c, 0x89, 0xef,
    0xe8, 0x00, 0x00, 0x00, 0x00,
    0x83, 0xf8, 0x08,
    0x74, 0x00,
    0x49, 0x83, 0xc4, 0x08,
    0x4d, 0x39, 0xe6,
    0x74, 0x00,
    0x4d, 0x8b, 0x2c, 0x24,
    0x4c, 0x89, 0xef,
    0x4c, 0x89, 0x6c, 0x24, 0x00,
    0xe8, 0x00, 0x00, 0x00, 0x00,
    0x83, 0xf8, 0x02,
    0x75, 0x00,
};
static const uint8_t kPat1Mask[] = {
    0xff, 0xff, 0xff,
    0xff, 0x00, 0x00, 0x00, 0x00,
    0xff, 0xff, 0xff,
    0xff, 0x00,
    0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff,
    0xff, 0x00,
    0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0x00,
    0xff, 0x00, 0x00, 0x00, 0x00,
    0xff, 0xff, 0xff,
    0xff, 0x00,
};

/*
 * Fallback pattern if compiler changes loop order/registers slightly:
 *   e8 ?? ?? ?? ??       call layerFor
 *   83 f8 08             cmp  $0x8, %eax
 *   74 ??                je   ...
 *   49 83 c4 08          add  $0x8, %r12
 *   4d 39 e6             cmp  %r12, %r14
 */
static const uint8_t kPat2Bytes[] = {
    0xe8, 0x00, 0x00, 0x00, 0x00,
    0x83, 0xf8, 0x08,
    0x74, 0x00,
    0x49, 0x83, 0xc4, 0x08,
    0x4d, 0x39, 0xe6,
};
static const uint8_t kPat2Mask[] = {
    0xff, 0x00, 0x00, 0x00, 0x00,
    0xff, 0xff, 0xff,
    0xff, 0x00,
    0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff,
};

static const SigPattern kPatterns[] = {
    {10, sizeof(kPat1Bytes), kPat1Bytes, kPat1Mask},
    {7,  sizeof(kPat2Bytes), kPat2Bytes, kPat2Mask},
};

#ifndef CF_SCAN_TEST_ONLY
static void strip_self_from_ld_preload(void)
{
    const char *env = getenv("LD_PRELOAD");
    if (!env || !strstr(env, SELF_LIB_NAME))
        return;

    char cleaned[4096];
    size_t out = 0;
    const char *p = env;

    while (*p) {
        while (*p == ':' || *p == ' ' || *p == '\t')
            ++p;
        if (!*p)
            break;
        const char *start = p;
        while (*p && *p != ':' && *p != ' ' && *p != '\t')
            ++p;
        size_t len = (size_t)(p - start);

        char entry[1024];
        if (len >= sizeof(entry))
            continue;
        memcpy(entry, start, len);
        entry[len] = '\0';

        if (strstr(entry, SELF_LIB_NAME))
            continue;

        if (out > 0 && out + 1 < sizeof(cleaned))
            cleaned[out++] = ':';
        if (out + len < sizeof(cleaned)) {
            memcpy(cleaned + out, entry, len);
            out += len;
        }
    }
    cleaned[out] = '\0';

    if (out == 0)
        unsetenv("LD_PRELOAD");
    else
        setenv("LD_PRELOAD", cleaned, 1);
}

static void write_status(const char *msg)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime || runtime[0] != '/')
        return;
    char path[512];
    int n = snprintf(path, sizeof(path), "%s/%s", runtime, STATUS_FILE_NAME);
    if (n < 0 || (size_t)n >= sizeof(path))
        return;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return;
    size_t len = strlen(msg);
    (void)write(fd, msg, len);
    close(fd);
}

#endif

static size_t find_unique_patch_offset(const uint8_t *buf, size_t size, size_t *out_pos)
{
    for (size_t pi = 0; pi < sizeof(kPatterns) / sizeof(kPatterns[0]); ++pi) {
        const SigPattern *pat = &kPatterns[pi];
        if (size < pat->len)
            continue;
        size_t count = 0;
        size_t found = 0;
        for (size_t i = 0; i + pat->len <= size; ++i) {
            /* Fast pre-filter on first masked byte */
            if ((buf[i] & pat->mask[0]) != (pat->bytes[0] & pat->mask[0]))
                continue;
            int ok = 1;
            for (size_t j = 1; j < pat->len; ++j) {
                if ((buf[i + j] & pat->mask[j]) != (pat->bytes[j] & pat->mask[j])) {
                    ok = 0;
                    break;
                }
            }
            if (ok) {
                found = i + (size_t)pat->offset;
                ++count;
                if (count > 1)
                    break;
            }
        }
        if (count == 1) {
            *out_pos = found;
            return 1;
        }
        if (count > 1)
            return count;
    }
    return 0;
}

#ifndef CF_SCAN_TEST_ONLY
static int apply_patch_in_process(void)
{
    FILE *fp = fopen("/proc/self/maps", "r");
    if (!fp) {
        write_status("error:no-maps\n");
        return 0;
    }

    char line[1024];
    int patched = 0;
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0)
        page_size = 4096;

    while (fgets(line, sizeof(line), fp)) {
        unsigned long start = 0;
        unsigned long end = 0;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &start, &end, perms) != 3)
            continue;
        if (perms[0] != 'r' || perms[2] != 'x')
            continue;
        if (!strstr(line, "/cutefish-compositor"))
            continue;
        if (end <= start)
            continue;

        const uint8_t *base = (const uint8_t *)(uintptr_t)start;
        size_t size = (size_t)(end - start);
        size_t pos = 0;
        size_t matches = find_unique_patch_offset(base, size, &pos);

        if (matches == 1) {
            uint8_t *target = (uint8_t *)(uintptr_t)(start + pos);
            if (*target != 0x08) {
                write_status("error:unexpected-byte\n");
                break;
            }
            uintptr_t page = (uintptr_t)target & ~((uintptr_t)page_size - 1u);
            if (mprotect((void *)page, (size_t)page_size, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
                write_status("error:mprotect\n");
                fprintf(stderr, "[cutefish-corners] mprotect failed: %s\n", strerror(errno));
                break;
            }
            *target = 0x7f; /* StackingLayer::AboveDock (8) -> impossible value (127) */
            __builtin___clear_cache((char *)target, (char *)target + 1);
            (void)mprotect((void *)page, (size_t)page_size, PROT_READ | PROT_EXEC);
            patched = 1;
            write_status("patched\n");
            break;
        }
        if (matches > 1) {
            write_status("error:ambiguous\n");
            fprintf(stderr, "[cutefish-corners] ambiguous match (%zu), leaving compositor unmodified\n", matches);
            break;
        }
    }

    fclose(fp);
    if (!patched) {
        write_status("error:no-match\n");
        fprintf(stderr, "[cutefish-corners] Overview signature not found, leaving compositor unmodified\n");
    }
    return patched;
}

__attribute__((constructor))
static void cf_corners_overview_init(void)
{
    const char *prog = program_invocation_short_name;
    if (!prog)
        return;

    /* Leave LD_PRELOAD intact inside cutefish-session so cutefish-compositor inherits it */
    if (strcmp(prog, "cutefish-session") == 0)
        return;

    /* Strip immediately for every other process (including compositor's own children!) */
    strip_self_from_ld_preload();

    if (strcmp(prog, "cutefish-compositor") == 0)
        (void)apply_patch_in_process();
}
#else
int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <cutefish-compositor-binary>\n", argv[0]);
        return 2;
    }
    FILE *fp = fopen(argv[1], "rb");
    if (!fp) {
        perror("fopen");
        return 1;
    }
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 0) {
        fclose(fp);
        return 1;
    }
    uint8_t *buf = malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return 1;
    }
    fclose(fp);

    size_t pos = 0;
    size_t matches = find_unique_patch_offset(buf, (size_t)sz, &pos);
    free(buf);
    if (matches == 1) {
        printf("COMPATIBLE offset=0x%zx\n", pos);
        return 0;
    }
    printf("INCOMPATIBLE matches=%zu\n", matches);
    return 1;
}
#endif

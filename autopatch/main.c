/* ampr-autopatch: background PS5 14.10 daemon that automatically prepares
 * unpacked ampr_emu game dumps (AMPRIDX3) by:
 *   1. Installing our 14.10-compatible libSceAmpr.sprx into <game>/fakelib/
 *      (backing up the original outside fakelib/ as libSceAmpr.sprx.orig).
 *   2. Redirecting sceKernelApr* imports in <game>/eboot.bin from libkernel
 *      to libSceAmpr (backing up eboot.bin.orig), bypassing sceKernelMprotect.
 *   3. Fixing known case mismatches referenced by eboot.bin
 *      (e.g. Il2cppUserAssemblies.prx -> Il2CppUserAssemblies.prx).
 *
 * Scans periodically so newly downloaded games are patched automatically.
 * Log: /data/ampr-autopatch/autopatch.log
 * SPRX source: /data/ampr-autopatch/libSceAmpr.sprx
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define STATE_DIR      "/data/ampr-autopatch"
#define SPRX_SRC_PATH  "/data/ampr-autopatch/libSceAmpr.sprx"
#define LOCK_PATH      "/data/ampr-autopatch/ampr-autopatch.lock"
#define LOG_PATH       "/data/ampr-autopatch/autopatch.log"
#define SCAN_INTERVAL  15
#define MIN_AGE_SEC    10
#define MAX_EBOOT_SZ   (192UL * 1024UL * 1024UL)

typedef struct {
    char type;
    int req_id;
    int priority;
    int msg_id;
    int target_id;
    int user_id;
    int unk1;
    int unk2;
    int app_id;
    int error_num;
    int unk3;
    uint8_t use_icon_image_uri;
    char message[1024];
    char uri[1024];
    char unkstr[1024];
} notify_request_t;

int sceKernelSendNotificationRequest(int device, notify_request_t *req, size_t size, int blocking);

static const char *const SCAN_ROOTS[] = {
    "/data/homebrew",
    "/data/etaHEN/games",
    "/mnt/usb0/homebrew",
    "/mnt/usb1/homebrew",
    "/mnt/ext0/homebrew",
    "/mnt/ext1/homebrew",
    NULL
};

static const char *const AMPR_PROBE_NIDS[] = {
    "8aI7R7WaOlc",
    "baQO9ez2gL4",
    "N-FSPA4S3nI",
    "a8uLzYY--tM",
    "mQ16-QdKv7k",
    "EDq5bqCqYpA",
    NULL
};

typedef struct {
    const char *nid;
    const char *name;
} apr_sym_t;

static const apr_sym_t APR_SYMS[] = {
    {"WT-5NKy42fw", "sceKernelAprResolveFilepathsToIds"},
    {"gEpBkcwxUjw", "sceKernelAprResolveFilepathsToIdsAndFileSizes"},
    {"i3HWvW35jao", "sceKernelAprResolveFilepathsWithPrefixToIds"},
    {"w5fcCG+t31g", "sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes"},
    {"eYAh2vlCY-U", "sceKernelAprResolveFilepathsToIdsForEach"},
    {"QzB4O+bJQyA", "sceKernelAprResolveFilepathsToIdsAndFileSizesForEach"},
    {"VB-BtuIW8Xc", "sceKernelAprResolveFilepathsWithPrefixToIdsForEach"},
    {"C+Khtbbx2g8", "sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizesForEach"},
    {"WvEu7yl3Ivg", "sceKernelAprGetFileSize"},
    {"ApkYaHb8Sek", "sceKernelAprGetFileStat"},
    {"eE4Szl8sil8", "sceKernelAprSubmitCommandBuffer"},
    {"Omr9X+YmT7I", "sceKernelAprSubmitCommandBuffer_TEST"},
    {"ASoW5WE-UPo", "sceKernelAprSubmitCommandBufferAndGetResult"},
    {"0ers1N4C9CY", "sceKernelAprSubmitCommandBufferAndGetResult_TEST"},
    {"qvMUCyyaCSI", "sceKernelAprSubmitCommandBufferAndGetId"},
    {"rqwFKI4PAiM", "sceKernelAprWaitCommandBuffer"},
    {"3GqBPApWgPY", "sceKernelWaitCommandBufferCompletion"},
    {NULL, NULL}
};

static uint8_t *g_sprx_data = NULL;
static size_t g_sprx_size = 0;

static void log_msg(const char *fmt, ...) {
    FILE *fp = fopen(LOG_PATH, "a");
    if (!fp) return;
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    if (tm) {
        fprintf(fp, "[%04d-%02d-%02d %02d:%02d:%02d] ",
                tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
                tm->tm_hour, tm->tm_min, tm->tm_sec);
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(fp, fmt, ap);
    va_end(ap);
    fputc('\n', fp);
    fclose(fp);
}

static void notify(const char *msg) {
    notify_request_t req;
    memset(&req, 0, sizeof(req));
    req.target_id = -1;
    snprintf(req.message, sizeof(req.message), "%s", msg);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

static bool file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool dir_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool ensure_dir(const char *path) {
    if (dir_exists(path)) return true;
    if (mkdir(path, 0777) == 0 || errno == EEXIST) {
        chmod(path, 0777);
        return true;
    }
    return false;
}

static bool read_file_all(const char *path, uint8_t **out_buf, size_t *out_sz, size_t max_sz) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    size_t sz = (size_t)st.st_size;
    if (sz == 0 || sz > max_sz) return false;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) {
        close(fd);
        return false;
    }
    size_t off = 0;
    while (off < sz) {
        ssize_t n = read(fd, buf + off, sz - off);
        if (n <= 0) {
            free(buf);
            close(fd);
            return false;
        }
        off += (size_t)n;
    }
    close(fd);
    *out_buf = buf;
    *out_sz = sz;
    return true;
}

static bool write_file_all(const char *path, const uint8_t *buf, size_t sz) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < sz) {
        ssize_t n = write(fd, buf + off, sz - off);
        if (n <= 0) {
            close(fd);
            return false;
        }
        off += (size_t)n;
    }
    close(fd);
    return true;
}

static bool copy_file(const char *src, const char *dst) {
    int in = open(src, O_RDONLY);
    if (in < 0) return false;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (out < 0) {
        close(in);
        return false;
    }
    uint8_t *tmp = (uint8_t *)malloc(256 * 1024);
    if (!tmp) {
        close(in);
        close(out);
        return false;
    }
    bool ok = true;
    for (;;) {
        ssize_t r = read(in, tmp, 256 * 1024);
        if (r == 0) break;
        if (r < 0) { ok = false; break; }
        ssize_t off = 0;
        while (off < r) {
            ssize_t w = write(out, tmp + off, (size_t)(r - off));
            if (w <= 0) { ok = false; break; }
            off += w;
        }
        if (!ok) break;
    }
    free(tmp);
    close(in);
    close(out);
    return ok;
}

static bool files_equal_bytes(const char *path, const uint8_t *ref, size_t ref_sz) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if ((size_t)st.st_size != ref_sz) return false;
    uint8_t *buf = NULL;
    size_t sz = 0;
    if (!read_file_all(path, &buf, &sz, ref_sz + 1)) return false;
    bool eq = (sz == ref_sz) && (memcmp(buf, ref, ref_sz) == 0);
    free(buf);
    return eq;
}

static bool has_pack_files(const char *game_dir) {
    DIR *d = opendir(game_dir);
    if (!d) return false;
    bool packed = false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "ampr_zstd", 9) == 0 ||
            strncmp(de->d_name, "ampr_lz4", 8) == 0 ||
            strstr(de->d_name, ".pak") != NULL) {
            packed = true;
            break;
        }
    }
    closedir(d);
    return packed;
}

typedef struct {
    char dir[512];
    time_t eboot_mtime;
    off_t eboot_size;
    size_t sprx_size;
} seen_entry_t;

#define MAX_SEEN 128
static seen_entry_t g_seen[MAX_SEEN];
static int g_seen_count = 0;

static bool is_seen(const char *dir, time_t mtime, off_t sz, size_t sprx_sz) {
    for (int i = 0; i < g_seen_count; i++) {
        if (strcmp(g_seen[i].dir, dir) == 0) {
            return g_seen[i].eboot_mtime == mtime &&
                   g_seen[i].eboot_size == sz &&
                   g_seen[i].sprx_size == sprx_sz;
        }
    }
    return false;
}

static void mark_seen(const char *dir, time_t mtime, off_t sz, size_t sprx_sz) {
    for (int i = 0; i < g_seen_count; i++) {
        if (strcmp(g_seen[i].dir, dir) == 0) {
            g_seen[i].eboot_mtime = mtime;
            g_seen[i].eboot_size = sz;
            g_seen[i].sprx_size = sprx_sz;
            return;
        }
    }
    if (g_seen_count < MAX_SEEN) {
        snprintf(g_seen[g_seen_count].dir, sizeof(g_seen[0].dir), "%s", dir);
        g_seen[g_seen_count].eboot_mtime = mtime;
        g_seen[g_seen_count].eboot_size = sz;
        g_seen[g_seen_count].sprx_size = sprx_sz;
        g_seen_count++;
    }
}

static const uint8_t *find_bytes(const uint8_t *hay, size_t hay_len,
                                 const uint8_t *needle, size_t nlen) {
    if (nlen == 0 || nlen > hay_len) return NULL;
    size_t limit = hay_len - nlen;
    uint8_t first = needle[0];
    for (size_t i = 0; i <= limit; i++) {
        const uint8_t *hit = (const uint8_t *)memchr(hay + i, first, limit - i + 1);
        if (!hit) return NULL;
        i = (size_t)(hit - hay);
        if (memcmp(hit, needle, nlen) == 0) return hit;
    }
    return NULL;
}

static bool mem_contains(const uint8_t *hay, size_t hay_len, const char *needle) {
    return find_bytes(hay, hay_len, (const uint8_t *)needle, strlen(needle)) != NULL;
}

static bool find_nid_suffix(const uint8_t *buf, size_t len, const char *nid,
                            size_t *out_suffix_off, char *out_suffix, size_t out_cap) {
    size_t nlen = strlen(nid);
    const uint8_t *p = buf;
    size_t rem = len;
    while (rem > nlen + 4) {
        const uint8_t *hit = find_bytes(p, rem, (const uint8_t *)nid, nlen);
        if (!hit) return false;
        size_t pos = (size_t)(hit - buf);
        if (pos + nlen + 4 <= len && hit[nlen] == '#') {
            /* Match <NID>#<lib>#<mod>\0 */
            size_t s = nlen + 1;
            int hashes = 1;
            while (pos + s < len && hit[s] != '\0' && s < nlen + 32) {
                if (hit[s] == '#') hashes++;
                s++;
            }
            if (hashes == 2 && pos + s < len && hit[s] == '\0') {
                size_t slen = s - nlen;
                if (slen + 1 <= out_cap) {
                    memcpy(out_suffix, hit + nlen, slen);
                    out_suffix[slen] = '\0';
                    *out_suffix_off = pos + nlen;
                    return true;
                }
            }
        }
        p = hit + 1;
        rem = len - (size_t)(p - buf);
    }
    return false;
}

static bool is_valid_ampr_index(const char *idx_path) {
    int fd = open(idx_path, O_RDONLY);
    if (fd < 0) return false;
    char magic[8];
    ssize_t n = read(fd, magic, sizeof(magic));
    close(fd);
    return n == 8 && memcmp(magic, "AMPRIDX3", 8) == 0;
}

static bool is_fake_self(const uint8_t *buf, size_t len) {
    if (len < 16) return false;
    uint32_t magic;
    memcpy(&magic, buf, 4);
    /* PS5 fake SELF (0xEEF51454) or PS4/legacy SELF (0x1D3D154F) */
    return magic == 0xEEF51454U || magic == 0x1D3D154FU;
}

static void process_game_dir(const char *game_dir, const char *game_name) {
    char idx_path[1024], eboot_path[1024], fakelib_dir[1024], sprx_path[1024];
    snprintf(idx_path, sizeof(idx_path), "%s/ampr_emu.index", game_dir);
    snprintf(eboot_path, sizeof(eboot_path), "%s/eboot.bin", game_dir);
    snprintf(fakelib_dir, sizeof(fakelib_dir), "%s/fakelib", game_dir);
    snprintf(sprx_path, sizeof(sprx_path), "%s/fakelib/libSceAmpr.sprx", game_dir);

    if (!file_exists(idx_path) || !file_exists(eboot_path)) return;
    if (!is_valid_ampr_index(idx_path)) return;

    struct stat st_eb;
    if (stat(eboot_path, &st_eb) != 0) return;
    time_t now = time(NULL);
    if (now > st_eb.st_mtime && (now - st_eb.st_mtime) < MIN_AGE_SEC) return;

    if (has_pack_files(game_dir)) {
        /* Skip packed titles (zstd/lz4/.pak) — they also require open/stat hooks. */
        mark_seen(game_dir, st_eb.st_mtime, st_eb.st_size, g_sprx_size);
        return;
    }

    if (is_seen(game_dir, st_eb.st_mtime, st_eb.st_size, g_sprx_size)) {
        return;
    }

    /* Fast path: check if SPRX already matches AND eboot has no unpatched APR imports. */
    bool sprx_ok = g_sprx_data && files_equal_bytes(sprx_path, g_sprx_data, g_sprx_size);

    uint8_t *eb = NULL;
    size_t eb_sz = 0;
    if (!read_file_all(eboot_path, &eb, &eb_sz, MAX_EBOOT_SZ)) return;
    if (!is_fake_self(eb, eb_sz)) {
        free(eb);
        mark_seen(game_dir, st_eb.st_mtime, st_eb.st_size, g_sprx_size);
        return;
    }

    char ampr_suffix[32] = {0};
    size_t dummy_off = 0;
    bool has_ampr_import = false;
    for (int i = 0; AMPR_PROBE_NIDS[i] != NULL; i++) {
        if (find_nid_suffix(eb, eb_sz, AMPR_PROBE_NIDS[i], &dummy_off, ampr_suffix, sizeof(ampr_suffix))) {
            has_ampr_import = true;
            break;
        }
    }
    if (!has_ampr_import) {
        free(eb);
        mark_seen(game_dir, st_eb.st_mtime, st_eb.st_size, g_sprx_size);
        return;
    }

    int patched_count = 0;
    size_t ampr_slen = strlen(ampr_suffix);
    for (int i = 0; APR_SYMS[i].nid != NULL; i++) {
        size_t off = 0;
        char old_suffix[32] = {0};
        if (!find_nid_suffix(eb, eb_sz, APR_SYMS[i].nid, &off, old_suffix, sizeof(old_suffix))) {
            continue;
        }
        if (strcmp(old_suffix, ampr_suffix) == 0) continue;
        if (strlen(old_suffix) != ampr_slen) {
            log_msg("SKIP %s: %s suffix len mismatch (%s vs %s)",
                    game_name, APR_SYMS[i].name, old_suffix, ampr_suffix);
            continue;
        }
        memcpy(eb + off, ampr_suffix, ampr_slen);
        patched_count++;
        log_msg("PATCH %s: %s @ 0x%zx (%s -> %s)",
                game_name, APR_SYMS[i].name, off, old_suffix, ampr_suffix);
    }

    bool did_anything = false;

    if (patched_count > 0) {
        char bak_path[1024];
        snprintf(bak_path, sizeof(bak_path), "%s/eboot.bin.orig", game_dir);
        if (!file_exists(bak_path)) {
            if (!copy_file(eboot_path, bak_path)) {
                log_msg("ERROR %s: failed to create backup %s (errno=%d)", game_name, bak_path, errno);
                free(eb);
                return;
            }
        }
        if (!write_file_all(eboot_path, eb, eb_sz)) {
            log_msg("ERROR %s: failed to write patched eboot.bin (errno=%d)", game_name, errno);
            free(eb);
            return;
        }
        did_anything = true;
    }

    /* Check known case mismatch: Il2cppUserAssemblies.prx -> Il2CppUserAssemblies.prx */
    if (mem_contains(eb, eb_sz, "Modules/Il2CppUserAssemblies.prx")) {
        char lower_prx[1024], upper_prx[1024];
        snprintf(lower_prx, sizeof(lower_prx), "%s/Media/Modules/Il2cppUserAssemblies.prx", game_dir);
        snprintf(upper_prx, sizeof(upper_prx), "%s/Media/Modules/Il2CppUserAssemblies.prx", game_dir);
        if (file_exists(lower_prx) && !file_exists(upper_prx)) {
            if (copy_file(lower_prx, upper_prx)) {
                log_msg("FIX %s: copied Il2cppUserAssemblies.prx -> Il2CppUserAssemblies.prx", game_name);
                did_anything = true;
            }
        }
    }

    free(eb);

    /* Ensure our 14.10 libSceAmpr.sprx is installed when needed. */
    if (!sprx_ok && g_sprx_data) {
        ensure_dir(fakelib_dir);
        char sprx_bak[1024];
        snprintf(sprx_bak, sizeof(sprx_bak), "%s/libSceAmpr.sprx.orig", game_dir);
        if (file_exists(sprx_path) && !file_exists(sprx_bak)) {
            copy_file(sprx_path, sprx_bak);
        }
        if (write_file_all(sprx_path, g_sprx_data, g_sprx_size)) {
            log_msg("INSTALL %s: updated fakelib/libSceAmpr.sprx (%zu bytes)", game_name, g_sprx_size);
            did_anything = true;
        } else {
            log_msg("ERROR %s: failed to write %s (errno=%d)", game_name, sprx_path, errno);
        }
    }

    if (did_anything) {
        char msg[160];
        snprintf(msg, sizeof(msg), "AMPR Autopatch: %.96s patched (%d APR imports)",
                 game_name, patched_count);
        notify(msg);
    }

    if (stat(eboot_path, &st_eb) == 0) {
        mark_seen(game_dir, st_eb.st_mtime, st_eb.st_size, g_sprx_size);
    }
}

static void scan_root(const char *root) {
    DIR *d = opendir(root);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char full[1024];
        snprintf(full, sizeof(full), "%s/%s", root, de->d_name);
        if (!dir_exists(full)) continue;
        process_game_dir(full, de->d_name);
    }
    closedir(d);
}

static bool reload_sprx(void) {
    uint8_t *buf = NULL;
    size_t sz = 0;
    if (!read_file_all(SPRX_SRC_PATH, &buf, &sz, 16UL * 1024UL * 1024UL)) {
        return false;
    }
    if (g_sprx_data && g_sprx_size == sz && memcmp(g_sprx_data, buf, sz) == 0) {
        free(buf);
        return true;
    }
    free(g_sprx_data);
    g_sprx_data = buf;
    g_sprx_size = sz;
    log_msg("Loaded SPRX %s (%zu bytes)", SPRX_SRC_PATH, g_sprx_size);
    return true;
}

int main(void) {
    ensure_dir(STATE_DIR);

    int lock_fd = open(LOCK_PATH, O_RDWR | O_CREAT, 0666);
    if (lock_fd < 0) {
        return 1;
    }
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        close(lock_fd);
        return 0; /* already running */
    }

    log_msg("ampr-autopatch started (pid=%d, interval=%ds)", (int)getpid(), SCAN_INTERVAL);
    if (!reload_sprx()) {
        log_msg("WARNING: %s not found yet; will retry on each scan", SPRX_SRC_PATH);
    }
    notify("AMPR Autopatch (14.10) started");

    for (;;) {
        reload_sprx();
        for (int i = 0; SCAN_ROOTS[i] != NULL; i++) {
            scan_root(SCAN_ROOTS[i]);
        }
        sleep(SCAN_INTERVAL);
    }
    return 0;
}

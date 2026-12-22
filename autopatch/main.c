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
#include <strings.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define STATE_DIR        "/data/ampr-autopatch"
#define SPRX_SRC_PATH    "/data/ampr-autopatch/libSceAmpr.sprx"
#define LOCK_PATH        "/data/ampr-autopatch/ampr-autopatch.lock"
#define LOG_PATH         "/data/ampr-autopatch/autopatch.log"
#define SEEN_EXFAT_PATH  "/data/ampr-autopatch/seen_exfat.txt"
#define EXFAT_MNT_DIR    "/mnt/ampr-autopatch"
#define SCAN_INTERVAL    15
#define MIN_AGE_SEC      10
#define MIN_EXFAT_AGE    20
#define MIN_EXFAT_SIZE   (1024ULL * 1024ULL)
#define MAX_EBOOT_SZ     (192UL * 1024UL * 1024UL)

/* PS5 LVD ioctl ABI (from ShadowMountPlus) */
#define LVD_CTRL_PATH                 "/dev/lvdctl"
#define SCE_LVD_IOC_ATTACH_V0         0xC0286D00UL
#define SCE_LVD_IOC_DETACH            0xC0286D01UL
#define LVD_ATTACH_IO_VERSION_V0      0u
#define LVD_ATTACH_FLAG_BASE          0x0004u
#define LVD_ATTACH_FLAG_SINGLE_SAVE   0x0010u
#define LVD_ATTACH_FLAGS_SINGLE_RW    (LVD_ATTACH_FLAG_BASE | LVD_ATTACH_FLAG_SINGLE_SAVE)
#define LVD_ATTACH_IMAGE_TYPE_SAVE    5u
#define LVD_SECTOR_SIZE_EXFAT         512u
#define LVD_SECONDARY_UNIT_IMAGE_IO   0x10000u
#define LVD_ENTRY_TYPE_FILE           1u
#define LVD_ENTRY_FLAG_NO_BITMAP      0x1u

typedef struct {
    uint16_t source_type;
    uint16_t flags;
    uint32_t reserved0;
    const char *path;
    uint64_t offset;
    uint64_t size;
    const char *bitmap_path;
    uint64_t bitmap_offset;
    uint64_t bitmap_size;
} lvd_ioctl_layer_v0_t;

typedef struct {
    uint32_t io_version;
    int32_t device_id;
    uint32_t sector_size;
    uint32_t secondary_unit;
    uint16_t flags;
    uint16_t image_type;
    uint32_t layer_count;
    uint64_t device_size;
    lvd_ioctl_layer_v0_t *layers_ptr;
} lvd_ioctl_attach_v0_t;

typedef struct {
    uint32_t reserved0;
    int32_t device_id;
    uint8_t reserved[0x20];
} lvd_ioctl_detach_t;

_Static_assert(sizeof(lvd_ioctl_attach_v0_t) == 0x28, "lvd attach v0 ABI size");
_Static_assert(sizeof(lvd_ioctl_detach_t) == 0x28, "lvd detach ABI size");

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

static void process_game_dir(const char *game_dir, const char *game_name, bool use_seen_cache) {
    char idx_path[1024], eboot_path[1024], fakelib_dir[1024], sprx_path[1024];
    snprintf(idx_path, sizeof(idx_path), "%s/ampr_emu.index", game_dir);
    snprintf(eboot_path, sizeof(eboot_path), "%s/eboot.bin", game_dir);
    snprintf(fakelib_dir, sizeof(fakelib_dir), "%s/fakelib", game_dir);
    snprintf(sprx_path, sizeof(sprx_path), "%s/fakelib/libSceAmpr.sprx", game_dir);

    if (!file_exists(idx_path) || !file_exists(eboot_path)) return;
    if (!is_valid_ampr_index(idx_path)) return;

    struct stat st_eb;
    if (stat(eboot_path, &st_eb) != 0) return;
    if (use_seen_cache) {
        time_t now = time(NULL);
        if (now > st_eb.st_mtime && (now - st_eb.st_mtime) < MIN_AGE_SEC) return;
    }

    if (has_pack_files(game_dir)) {
        /* Skip packed titles (zstd/lz4/.pak) — they also require open/stat hooks. */
        if (use_seen_cache) mark_seen(game_dir, st_eb.st_mtime, st_eb.st_size, g_sprx_size);
        return;
    }

    if (use_seen_cache && is_seen(game_dir, st_eb.st_mtime, st_eb.st_size, g_sprx_size)) {
        return;
    }

    /* Fast path: check if SPRX already matches AND eboot has no unpatched APR imports. */
    bool sprx_ok = g_sprx_data && files_equal_bytes(sprx_path, g_sprx_data, g_sprx_size);

    uint8_t *eb = NULL;
    size_t eb_sz = 0;
    if (!read_file_all(eboot_path, &eb, &eb_sz, MAX_EBOOT_SZ)) return;
    if (!is_fake_self(eb, eb_sz)) {
        free(eb);
        if (use_seen_cache) mark_seen(game_dir, st_eb.st_mtime, st_eb.st_size, g_sprx_size);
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
        if (use_seen_cache) mark_seen(game_dir, st_eb.st_mtime, st_eb.st_size, g_sprx_size);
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
            if (!use_seen_cache) {
                /* Inside an .exfat image, verify free space before copying eboot.bin. */
                struct statfs sfs;
                if (statfs(game_dir, &sfs) == 0) {
                    uint64_t avail = (uint64_t)(sfs.f_bavail > 0 ? sfs.f_bavail : 0) * (uint64_t)sfs.f_bsize;
                    uint64_t need = (uint64_t)eb_sz + (uint64_t)g_sprx_size + (4ULL * 1024ULL * 1024ULL);
                    if (avail < need) {
                        log_msg("ERROR %s: not enough free space in image (%llu < %llu bytes)",
                                game_name, (unsigned long long)avail, (unsigned long long)need);
                        free(eb);
                        return;
                    }
                }
            }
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

    if (use_seen_cache && stat(eboot_path, &st_eb) == 0) {
        mark_seen(game_dir, st_eb.st_mtime, st_eb.st_size, g_sprx_size);
    }
}

/* ---------- Automatic .exfat support (LVD + exfatfs) ---------- */

static void load_seen_exfat_cache(void) {
    FILE *fp = fopen(SEEN_EXFAT_PATH, "r");
    if (!fp) return;
    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        long long sz = 0, mt = 0;
        unsigned long long sprx_sz = 0;
        char path[512];
        if (sscanf(line, "%lld %lld %llu %511[^\r\n]", &sz, &mt, &sprx_sz, path) == 4) {
            mark_seen(path, (time_t)mt, (off_t)sz, (size_t)sprx_sz);
        }
    }
    fclose(fp);
}

static void save_seen_exfat_entry(const char *path, time_t mtime, off_t sz, size_t sprx_sz) {
    mark_seen(path, mtime, sz, sprx_sz);
    FILE *fp = fopen(SEEN_EXFAT_PATH, "w");
    if (!fp) return;
    for (int i = 0; i < g_seen_count; i++) {
        size_t len = strlen(g_seen[i].dir);
        if (len > 6 && strcasecmp(g_seen[i].dir + len - 6, ".exfat") == 0) {
            fprintf(fp, "%lld %lld %llu %s\n",
                    (long long)g_seen[i].eboot_size,
                    (long long)g_seen[i].eboot_mtime,
                    (unsigned long long)g_seen[i].sprx_size,
                    g_seen[i].dir);
        }
    }
    fclose(fp);
}

static bool is_exfat_filename(const char *name) {
    size_t len = strlen(name);
    return len > 6 && strcasecmp(name + len - 6, ".exfat") == 0;
}

static bool has_download_marker(const char *path) {
    char tmp[1088];
    snprintf(tmp, sizeof(tmp), "%s.part", path);
    if (file_exists(tmp)) return true;
    snprintf(tmp, sizeof(tmp), "%s.resume", path);
    if (file_exists(tmp)) return true;
    return false;
}

static bool has_exfat_magic(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    uint8_t hdr[16];
    ssize_t n = read(fd, hdr, sizeof(hdr));
    close(fd);
    return n == (ssize_t)sizeof(hdr) && memcmp(hdr + 3, "EXFAT   ", 8) == 0;
}

static bool is_image_currently_mounted(const char *filename) {
    char stem[256];
    snprintf(stem, sizeof(stem), "%s", filename);
    size_t slen = strlen(stem);
    if (slen > 6 && strcasecmp(stem + slen - 6, ".exfat") == 0) {
        stem[slen - 6] = '\0';
    }
    int count = getfsstat(NULL, 0, MNT_NOWAIT);
    if (count <= 0) return false;
    struct statfs *buf = (struct statfs *)calloc((size_t)count + 8, sizeof(struct statfs));
    if (!buf) return false;
    int got = getfsstat(buf, (long)(((size_t)count + 8) * sizeof(struct statfs)), MNT_NOWAIT);
    bool busy = false;
    for (int i = 0; i < got; i++) {
        if (strcmp(buf[i].f_mntonname, EXFAT_MNT_DIR) == 0) {
            busy = true;
            break;
        }
        if (strncmp(buf[i].f_mntonname, "/mnt/shadowmnt/", 15) == 0 ||
            strncmp(buf[i].f_mntonname, "/mnt/ps5upload/", 15) == 0) {
            if (stem[0] != '\0' && strstr(buf[i].f_mntonname, stem) != NULL) {
                busy = true;
                break;
            }
        }
    }
    free(buf);
    return busy;
}

static bool wait_dev_state(const char *devpath, bool want_exists, int retries) {
    for (int i = 0; i < retries; i++) {
        struct stat st;
        if (stat(devpath, &st) == 0) {
            if (want_exists) return true;
        } else if (!want_exists && (errno == ENOENT || errno == ENOTDIR)) {
            return true;
        }
        usleep(100000);
    }
    return false;
}

static bool lvd_attach_rw(const char *img_path, uint64_t img_size, int *out_unit, char *out_dev, size_t dev_cap) {
    int fd = open(LVD_CTRL_PATH, O_RDWR);
    if (fd < 0) {
        log_msg("EXFAT open %s failed: errno=%d", LVD_CTRL_PATH, errno);
        return false;
    }
    lvd_ioctl_layer_v0_t layer;
    memset(&layer, 0, sizeof(layer));
    layer.source_type = LVD_ENTRY_TYPE_FILE;
    layer.flags = LVD_ENTRY_FLAG_NO_BITMAP;
    layer.path = img_path;
    layer.offset = 0;
    layer.size = img_size;

    lvd_ioctl_attach_v0_t req;
    memset(&req, 0, sizeof(req));
    req.io_version = LVD_ATTACH_IO_VERSION_V0;
    req.device_id = -1;
    req.sector_size = LVD_SECTOR_SIZE_EXFAT;
    req.secondary_unit = LVD_SECONDARY_UNIT_IMAGE_IO;
    req.flags = LVD_ATTACH_FLAGS_SINGLE_RW;
    req.image_type = LVD_ATTACH_IMAGE_TYPE_SAVE;
    req.layer_count = 1;
    req.device_size = img_size;
    req.layers_ptr = &layer;

    int ret = ioctl(fd, SCE_LVD_IOC_ATTACH_V0, &req);
    int err = errno;
    close(fd);
    if (ret != 0 || req.device_id < 0) {
        log_msg("EXFAT lvd attach failed for %s: ret=%d errno=%d unit=%d", img_path, ret, err, req.device_id);
        return false;
    }
    *out_unit = req.device_id;
    snprintf(out_dev, dev_cap, "/dev/lvd%d", req.device_id);
    if (!wait_dev_state(out_dev, true, 50)) {
        log_msg("EXFAT device %s did not appear", out_dev);
        int dfd = open(LVD_CTRL_PATH, O_RDWR);
        if (dfd >= 0) {
            lvd_ioctl_detach_t dreq;
            memset(&dreq, 0, sizeof(dreq));
            dreq.device_id = req.device_id;
            ioctl(dfd, SCE_LVD_IOC_DETACH, &dreq);
            close(dfd);
        }
        return false;
    }
    return true;
}

static void lvd_detach(int unit_id, const char *devpath) {
    int fd = open(LVD_CTRL_PATH, O_RDWR);
    if (fd >= 0) {
        lvd_ioctl_detach_t dreq;
        memset(&dreq, 0, sizeof(dreq));
        dreq.device_id = unit_id;
        if (ioctl(fd, SCE_LVD_IOC_DETACH, &dreq) != 0) {
            log_msg("EXFAT lvd detach unit=%d failed: errno=%d", unit_id, errno);
        }
        close(fd);
    }
    wait_dev_state(devpath, false, 50);
}

static bool mount_exfat_rw(const char *devname, const char *mnt_dir) {
    ensure_dir(mnt_dir);
    char errmsg[256];
    memset(errmsg, 0, sizeof(errmsg));
#define IOV_STR(s) { (void *)(s), (s) ? strlen(s) + 1 : 0 }
    struct iovec iov[] = {
        IOV_STR("from"),        IOV_STR(devname),
        IOV_STR("fspath"),      IOV_STR(mnt_dir),
        IOV_STR("fstype"),      IOV_STR("exfatfs"),
        IOV_STR("budgetid"),    IOV_STR("game"),
        IOV_STR("large"),       IOV_STR("yes"),
        IOV_STR("timezone"),    IOV_STR("static"),
        IOV_STR("async"),       IOV_STR(NULL),
        IOV_STR("noatime"),     IOV_STR(NULL),
        IOV_STR("ignoreacl"),   IOV_STR(NULL),
        IOV_STR("automounted"), IOV_STR(NULL),
        IOV_STR("errmsg"),      { (void *)errmsg, sizeof(errmsg) },
    };
#undef IOV_STR
    if (nmount(iov, (unsigned int)(sizeof(iov) / sizeof(iov[0])), 0) != 0) {
        log_msg("EXFAT nmount rw failed for %s: errno=%d msg=%s", devname, errno, errmsg);
        return false;
    }
    struct statfs sfs;
    if (statfs(mnt_dir, &sfs) != 0 || strcmp(sfs.f_fstypename, "exfatfs") != 0) {
        log_msg("EXFAT nmount verification failed for %s", mnt_dir);
        unmount(mnt_dir, 0);
        return false;
    }
    return true;
}

static void process_exfat_image(const char *img_path, const char *img_name) {
    struct stat st;
    if (stat(img_path, &st) != 0 || !S_ISREG(st.st_mode)) return;
    if ((uint64_t)st.st_size < MIN_EXFAT_SIZE) return;
    if (has_download_marker(img_path)) return;

    time_t now = time(NULL);
    if (now > st.st_mtime && (now - st.st_mtime) < MIN_EXFAT_AGE) return;

    if (is_seen(img_path, st.st_mtime, st.st_size, g_sprx_size)) return;
    if (is_image_currently_mounted(img_name)) {
        /* ShadowMount+ or a game currently holds this image; retry next cycle. */
        return;
    }
    if (!has_exfat_magic(img_path)) {
        save_seen_exfat_entry(img_path, st.st_mtime, st.st_size, g_sprx_size);
        return;
    }

    int unit = -1;
    char devname[64];
    if (!lvd_attach_rw(img_path, (uint64_t)st.st_size, &unit, devname, sizeof(devname))) {
        return;
    }
    if (!mount_exfat_rw(devname, EXFAT_MNT_DIR)) {
        rmdir(EXFAT_MNT_DIR);
        lvd_detach(unit, devname);
        return;
    }

    log_msg("EXFAT inspecting %s (unit=%d)", img_name, unit);
    process_game_dir(EXFAT_MNT_DIR, img_name, false);

    sync();
    bool unmounted = false;
    for (int i = 0; i < 10; i++) {
        if (unmount(EXFAT_MNT_DIR, 0) == 0 || errno == EINVAL || errno == ENOENT) {
            unmounted = true;
            break;
        }
        usleep(200000);
    }
    if (!unmounted) {
        log_msg("ERROR EXFAT unmount %s failed (errno=%d); leaving unit=%d attached", EXFAT_MNT_DIR, errno, unit);
        return;
    }
    rmdir(EXFAT_MNT_DIR);
    lvd_detach(unit, devname);

    struct stat st_after;
    if (stat(img_path, &st_after) == 0) {
        save_seen_exfat_entry(img_path, st_after.st_mtime, st_after.st_size, g_sprx_size);
    } else {
        save_seen_exfat_entry(img_path, st.st_mtime, st.st_size, g_sprx_size);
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
        if (dir_exists(full)) {
            process_game_dir(full, de->d_name, true);
        } else if (is_exfat_filename(de->d_name) && file_exists(full)) {
            process_exfat_image(full, de->d_name);
        }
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

    log_msg("ampr-autopatch started (pid=%d, interval=%ds, exfat=on)", (int)getpid(), SCAN_INTERVAL);
    load_seen_exfat_cache();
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

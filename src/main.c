/* main.c — ncm2mp3 命令行：批量、多线程、流式、低内存 */
#include "ncm.h"
#include "tags.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

typedef struct {
    int jobs;
    const char *out_dir;
    int recursive;
    int cover;
    int tags;
    int overwrite;
    int quiet;
    int info_only;
} options;

static options opt = {0, NULL, 0, 1, 1, 1, 0, 0};

static char **g_files;
static size_t g_nfiles, g_cap;
static atomic_size_t g_next;
static pthread_mutex_t g_out = PTHREAD_MUTEX_INITIALIZER;
static atomic_ullong g_bytes, g_ok, g_fail;
static atomic_uint g_tmpseq;
static char **g_assigned;
static size_t g_nassigned, g_cassigned;

static double now_sec(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
}

static void add_file(const char *path) {
    if (g_nfiles == g_cap) {
        g_cap = g_cap ? g_cap * 2 : 64;
        g_files = realloc(g_files, g_cap * sizeof(*g_files));
        if (!g_files) { perror("realloc"); exit(1); }
    }
    g_files[g_nfiles++] = strdup(path);
}

static int has_ext(const char *name, const char *ext) {
    size_t n = strlen(name), e = strlen(ext);
    if (n <= e) return 0;
    for (size_t i = 0; i < e; i++) {
        char a = name[n - e + i], b = ext[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

static void walk(const char *path) {
    DIR *d = opendir(path);
    if (!d) { add_file(path); return; }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char full[4096];
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        struct stat st;
        if (lstat(full, &st)) continue;
        if (S_ISDIR(st.st_mode)) { if (opt.recursive) walk(full); }
        else if (S_ISREG(st.st_mode) && has_ext(e->d_name, ".ncm")) add_file(full);
    }
    closedir(d);
}

static void mkdirs(const char *path) {
    char tmp[4096];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    }
    mkdir(tmp, 0755);
}

static void sanitize(char *s) {
    for (char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
            *p = '_';
    }
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '.')) s[--n] = 0;
    if (!n) snprintf(s, 8, "output");
}

static void build_out(const char *in, const char *fmt, const ncm_info *info,
                      char *out, size_t cap) {
    char name[NCM_MAX_ARTIST + NCM_MAX_TITLE + NCM_MAX_ALBUM + 64];
    if (info->title[0]) {
        if (info->artist[0]) snprintf(name, sizeof(name), "%s - %s", info->artist, info->title);
        else snprintf(name, sizeof(name), "%s", info->title);
    } else {
        const char *base = strrchr(in, '/');
        base = base ? base + 1 : in;
        snprintf(name, sizeof(name), "%s", base);
        char *dot = strrchr(name, '.');
        if (dot) *dot = 0;
    }
    sanitize(name);

    if (opt.out_dir) {
        snprintf(out, cap, "%s/%s.%s", opt.out_dir, name, fmt);
    } else {
        char dir[4096];
        snprintf(dir, sizeof(dir), "%s", in);
        char *slash = strrchr(dir, '/');
        if (slash) *slash = 0; else snprintf(dir, sizeof(dir), ".");
        snprintf(out, cap, "%s/%s.%s", dir, name, fmt);
    }
}

static void progress_cb(void *ud, uint64_t done, uint64_t total) {
    (void)ud;
    if (opt.quiet || !isatty(STDERR_FILENO)) return;
    static const char spin[] = "|/-\\";
    static int tick;
    double pct = total ? (double)done * 100.0 / (double)total : 100.0;
    int bars = (int)(pct / 4);
    fprintf(stderr, "\r    [");
    for (int i = 0; i < 25; i++) fputc(i < bars ? '#' : ' ', stderr);
    fprintf(stderr, "] %5.1f%%  %.1f MB  %c", pct, (double)done / 1048576.0, spin[tick++ & 3]);
    fflush(stderr);
}

static int process(const char *in) {
    int fd = open(in, O_RDONLY);
    if (fd < 0) {
        pthread_mutex_lock(&g_out);
        printf("\033[31m✗\033[0m %s 无法打开: %s\n", in, strerror(errno));
        pthread_mutex_unlock(&g_out);
        atomic_fetch_add(&g_fail, 1);
        return -1;
    }
    struct stat st;
    fstat(fd, &st);

    ncm_info info;
    char err[256] = {0};
    if (ncm_parse(fd, (uint64_t)st.st_size, &info, err, sizeof(err))) {
        pthread_mutex_lock(&g_out);
        printf("\033[31m✗\033[0m %s %s\n", in, err);
        pthread_mutex_unlock(&g_out);
        close(fd);
        atomic_fetch_add(&g_fail, 1);
        return -1;
    }

    if (opt.info_only) {
        pthread_mutex_lock(&g_out);
        printf("{\"file\":\"%s\",\"title\":\"%s\",\"artist\":\"%s\",\"album\":\"%s\","
               "\"format\":\"%s\",\"audio_off\":%llu,\"audio_len\":%llu,\"cover\":%u}\n",
               in, info.title, info.artist, info.album, ncm_detect_format(&info),
               (unsigned long long)info.audio_off, (unsigned long long)info.audio_len,
               (unsigned)(info.cover ? info.cover_len : 0));
        pthread_mutex_unlock(&g_out);
        close(fd);
        ncm_info_free(&info);
        return 0;
    }

    const char *fmt = ncm_detect_format(&info);
    char out[4096];
    build_out(in, fmt, &info, out, sizeof(out));

    if (opt.out_dir) mkdirs(opt.out_dir);
    if (!opt.overwrite && access(out, F_OK) == 0) {
        pthread_mutex_lock(&g_out);
        printf("\033[33m•\033[0m %s 已存在，跳过\n", out);
        pthread_mutex_unlock(&g_out);
        close(fd);
        ncm_info_free(&info);
        return 0;
    }

    /* 同批次同名输出加序号，避免互相覆盖 */
    pthread_mutex_lock(&g_out);
    int dup = 0;
    for (;;) {
        int used = 0;
        for (size_t k = 0; k < g_nassigned; k++)
            if (!strcmp(g_assigned[k], out)) { used = 1; break; }
        if (!used) break;
        dup++;
        char stem[4096];
        snprintf(stem, sizeof(stem), "%s", out);
        char *dot = strrchr(stem, '.');
        if (dot) {
            *dot = 0;
            snprintf(out, 4096, "%s (%d).%s", stem, dup + 1, dot + 1);
        } else {
            snprintf(out, 4096, "%s (%d)", stem, dup + 1);
        }
    }
    if (g_nassigned == g_cassigned) {
        g_cassigned = g_cassigned ? g_cassigned * 2 : 64;
        g_assigned = realloc(g_assigned, g_cassigned * sizeof(*g_assigned));
    }
    g_assigned[g_nassigned++] = strdup(out);
    pthread_mutex_unlock(&g_out);

    char tmp[4300];
    snprintf(tmp, sizeof(tmp), "%s.part.%u", out, atomic_fetch_add(&g_tmpseq, 1));
    int ofd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (ofd < 0) {
        pthread_mutex_lock(&g_out);
        printf("\033[31m✗\033[0m %s 无法写入: %s\n", tmp, strerror(errno));
        pthread_mutex_unlock(&g_out);
        close(fd);
        ncm_info_free(&info);
        atomic_fetch_add(&g_fail, 1);
        return -1;
    }

    int want_tags = opt.tags && (info.title[0] || info.artist[0] || info.album[0] ||
                                 (opt.cover && info.cover_len));
    uint64_t skip = 0, trim = 0;
    int failed = 0;

    if (want_tags) {
        if (!strcmp(fmt, "mp3")) {
            if (mp3_write_tag(ofd, &info, opt.cover)) { failed = 1; }
            else {
                skip = mp3_id3v2_size(fd, &info);
                trim = mp3_id3v1_size(fd, &info);
            }
        } else if (!strcmp(fmt, "flac")) {
            int64_t frames = flac_write_meta(fd, ofd, &info, opt.cover);
            if (frames < 0) failed = 1;
            else skip = (uint64_t)frames - info.audio_off;
        }
    }

    double t0 = now_sec();
    int64_t written = -1;
    if (!failed) {
        written = ncm_decrypt_stream(fd, ofd, &info, skip, trim, err, sizeof(err),
                                     isatty(STDERR_FILENO) && !opt.quiet ? progress_cb : NULL, NULL);
    }
    if (isatty(STDERR_FILENO) && !opt.quiet && !opt.info_only && written >= 0)
        fprintf(stderr, "\r%*s\r", 70, "");
    double dt = now_sec() - t0;

    close(fd);
    ncm_info_free(&info);

    if (written < 0 || failed) {
        close(ofd);
        unlink(tmp);
        pthread_mutex_lock(&g_out);
        printf("\033[31m✗\033[0m %s %s\n", in, failed ? "标签写入失败" : err);
        pthread_mutex_unlock(&g_out);
        atomic_fetch_add(&g_fail, 1);
        return -1;
    }
    if (close(ofd)) { unlink(tmp); atomic_fetch_add(&g_fail, 1); return -1; }
    if (rename(tmp, out)) {
        unlink(tmp);
        pthread_mutex_lock(&g_out);
        printf("\033[31m✗\033[0m 重命名失败: %s\n", strerror(errno));
        pthread_mutex_unlock(&g_out);
        atomic_fetch_add(&g_fail, 1);
        return -1;
    }

    atomic_fetch_add(&g_ok, 1);
    atomic_fetch_add(&g_bytes, (unsigned long long)written);

    pthread_mutex_lock(&g_out);
    const char *base = strrchr(out, '/');
    base = base ? base + 1 : out;
    double mb = (double)written / 1048576.0;
    double speed = dt > 0.0005 ? mb / dt : 0;
    printf("\033[32m✓\033[0m %-52.52s %8.2f MB  %6.3f s  %7.1f MB/s\n",
           base, mb, dt, speed);
    fflush(stdout);
    pthread_mutex_unlock(&g_out);
    return 0;
}

static void *worker(void *arg) {
    (void)arg;
    for (;;) {
        size_t i = atomic_fetch_add(&g_next, 1);
        if (i >= g_nfiles) break;
        process(g_files[i]);
    }
    return NULL;
}

static void usage(const char *prog) {
    printf(
        "ncm2mp3 %s — 网易云 NCM 极速转换（流式 / 多线程 / 低内存）\n\n"
        "用法: %s [选项] <文件或目录>...\n\n"
        "选项:\n"
        "  -o, --out DIR     输出目录（默认与源文件同目录）\n"
        "  -j, --jobs N      并发文件数（默认 8）\n"
        "  -r, --recursive   递归处理子目录\n"
        "      --no-cover    不写入封面\n"
        "      --no-tags     不写入任何标签（纯音频）\n"
        "      --info        只解析并输出元信息（JSON 行）\n"
        "      --no-overwrite 已存在则跳过\n"
        "  -q, --quiet       静默（只输出错误）\n"
        "  -h, --help        显示帮助\n",
        "1.0.0", prog);
}

int main(int argc, char **argv) {
    int i;
    opt.jobs = 8;
    const char *inputs[1024];
    int ninputs = 0;

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-o") || !strcmp(a, "--out")) { if (++i < argc) opt.out_dir = argv[i]; }
        else if (!strcmp(a, "-j") || !strcmp(a, "--jobs")) { if (++i < argc) opt.jobs = atoi(argv[i]); }
        else if (!strcmp(a, "-r") || !strcmp(a, "--recursive")) opt.recursive = 1;
        else if (!strcmp(a, "--no-cover")) opt.cover = 0;
        else if (!strcmp(a, "--no-tags")) opt.tags = 0;
        else if (!strcmp(a, "--no-overwrite")) opt.overwrite = 0;
        else if (!strcmp(a, "--info")) opt.info_only = 1;
        else if (!strcmp(a, "-q") || !strcmp(a, "--quiet")) opt.quiet = 1;
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(argv[0]); return 0; }
        else if (a[0] == '-' && a[1]) { fprintf(stderr, "未知选项: %s\n", a); return 2; }
        else if (ninputs < 1024) inputs[ninputs++] = a;
    }
    if (!ninputs) { usage(argv[0]); return 2; }
    if (opt.jobs < 1) opt.jobs = 1;
    if (opt.jobs > 64) opt.jobs = 64;

    for (i = 0; i < ninputs; i++) {
        struct stat st;
        if (stat(inputs[i], &st)) { fprintf(stderr, "无法访问 %s: %s\n", inputs[i], strerror(errno)); continue; }
        if (S_ISDIR(st.st_mode)) walk(inputs[i]);
        else add_file(inputs[i]);
    }
    if (!g_nfiles) { fprintf(stderr, "没有找到 .ncm 文件\n"); return 1; }

    double t0 = now_sec();
    if (!opt.info_only && !opt.quiet)
        printf("\033[36mNCM → 音频\033[0m  %zu 个文件  %d 并发\n", g_nfiles, opt.jobs);

    size_t workers = (size_t)opt.jobs;
    if (workers > g_nfiles) workers = g_nfiles;
    pthread_t *th = calloc(workers, sizeof(*th));
    for (size_t k = 0; k < workers; k++) pthread_create(&th[k], NULL, worker, NULL);
    for (size_t k = 0; k < workers; k++) pthread_join(th[k], NULL);
    free(th);

    double dt = now_sec() - t0;
    if (!opt.info_only && !opt.quiet) {
        double mb = (double)g_bytes / 1048576.0;
        printf("\n\033[36m完成\033[0m  成功 %llu  失败 %llu  %.2f MB  耗时 %.3f s  平均 %.1f MB/s\n",
               (unsigned long long)g_ok, (unsigned long long)g_fail, mb, dt,
               dt > 0 ? mb / dt : 0.0);
    }
    for (size_t k = 0; k < g_nfiles; k++) free(g_files[k]);
    free(g_files);
    return g_fail ? 1 : 0;
}

/* In-game Community Map Browser backed by https://github.com/settlers-united/s3-maps.
 * Fetches the map catalog and downloads .map files asynchronously on detached worker
 * threads using the system `curl` binary via fork/execvp (zero shell interpolation and
 * zero extra TLS library dependencies on macOS or Linux). */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../recomp/recomp.h"
#include "rt.h"

#define MAP_REPO "settlers-united/s3-maps"
#define MAP_API_TREE "https://api.github.com/repos/" MAP_REPO "/git/trees/HEAD?recursive=1"
#define MAX_CATALOG_MAPS 1200
#define MAP_MAX_BYTES (8u * 1024u * 1024u)

static pthread_mutex_t mb_mu = PTHREAD_MUTEX_INITIALIZER;
static MapBrowserItem *mb_items;
static int mb_count;
static bool mb_loaded;
static bool mb_loading;
static bool mb_offline;
static bool mb_starter_busy;
static uint32_t mb_gen = 1;
static char mb_branch[32] = "master";
static char mb_status[160] = "Click Refresh to load community maps";

static void bump_gen_locked(void)
{
    mb_gen++;
}

static bool has_map_ext(const char *s)
{
    size_t n = strlen(s);
    return n > 4 && strcasecmp(s + n - 4, ".map") == 0;
}

static int infer_players(const char *stem)
{
    /* Leading number: e.g. "2er_...", "4-...", "8_..." */
    if (isdigit((unsigned char)stem[0])) {
        int v = stem[0] - '0';
        int pos = 1;
        if (isdigit((unsigned char)stem[1])) {
            v = v * 10 + (stem[1] - '0');
            pos = 2;
        }
        char next = stem[pos];
        if (v >= 1 && v <= 20) {
            if (next == 0 || next == '-' || next == '_' || next == '.' || next == ' ')
                return v;
            if ((next == 'e' || next == 'E') && (stem[pos + 1] == 'r' || stem[pos + 1] == 'R')) {
                char a = stem[pos + 2];
                if (a == 0 || a == '-' || a == '_' || a == '.' || a == ' ')
                    return v;
            }
        }
    }
    /* Match "NvM" anywhere (e.g. "2v2", "3v3") */
    for (const char *p = stem; p[0] && p[1] && p[2]; p++) {
        if (isdigit((unsigned char)p[0]) && (p[1] == 'v' || p[1] == 'V') && isdigit((unsigned char)p[2])) {
            int n = (p[0] - '0') + (p[2] - '0');
            if (n >= 2 && n <= 20)
                return n;
        }
    }
    return 0;
}

static void mkdir_p(const char *dir)
{
    char tmp[VFS_HOST_MAX];
    snprintf(tmp, sizeof tmp, "%s", dir);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static bool user_maps_dir(char *out, size_t n)
{
    if (opt.user_dir && opt.user_dir[0]) {
        snprintf(out, n, "%s/Map/User", opt.user_dir);
        return true;
    }
    if (opt.game_dir && opt.game_dir[0]) {
        snprintf(out, n, "%s/Map/User", opt.game_dir);
        return true;
    }
    return false;
}

static bool file_exists_ci(const char *dir, const char *name)
{
    DIR *d = opendir(dir);
    if (!d)
        return false;
    bool found = false;
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcasecmp(e->d_name, name)) {
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
}

static void refresh_installed_flags_locked(void)
{
    char udir[VFS_HOST_MAX] = "", gdir[VFS_HOST_MAX] = "";
    bool has_u = opt.user_dir && opt.user_dir[0];
    bool has_g = opt.game_dir && opt.game_dir[0];
    if (has_u)
        snprintf(udir, sizeof udir, "%s/Map/User", opt.user_dir);
    if (has_g)
        snprintf(gdir, sizeof gdir, "%s/Map/User", opt.game_dir);

    for (int i = 0; i < mb_count; i++) {
        bool in_u = has_u && file_exists_ci(udir, mb_items[i].name);
        bool in_g = has_g && file_exists_ci(gdir, mb_items[i].name);
        mb_items[i].installed = in_u || in_g;
        mb_items[i].removable = in_u;
    }
}

/* -q ignores ~/.curlrc. HTTPS only, including redirects. No shell. */
static void curl_silence(int fd)
{
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull < 0)
        return;
    dup2(devnull, fd);
    if (devnull != fd)
        close(devnull);
}

static bool branch_name_ok(const char *b)
{
    size_t n = 0;
    if (!b || !b[0])
        return false;
    for (const char *p = b; *p; p++, n++) {
        unsigned char c = (unsigned char)*p;
        if (n >= 31)
            return false;
        if (c == '.') {
            if (p[1] == '.')
                return false;
            continue;
        }
        if (c == '/') {
            if (p == b || p[1] == 0 || p[1] == '/')
                return false;
            continue;
        }
        if (!isalnum(c) && c != '-' && c != '_')
            return false;
    }
    return true;
}

static bool map_file_name_ok(const char *name)
{
    size_t n;
    if (!name || name[0] == '.' || !has_map_ext(name))
        return false;
    n = strlen(name);
    if (n >= 128)
        return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7f || c == '/' || c == '\\' || c == ':')
            return false;
    }
    return true;
}

static bool map_rel_path_ok(const char *path)
{
    if (!path || !path[0] || path[0] == '/' || strlen(path) >= 256)
        return false;
    const char *p = path;
    while (*p) {
        if (p[0] == '.' && p[1] == '.' && (p[2] == '/' || p[2] == 0))
            return false;
        const char *slash = strchr(p, '/');
        if (!slash)
            return map_file_name_ok(p);
        if (slash == p)
            return false;
        p = slash + 1;
    }
    return false;
}

/* Safe fork+execvp curl helper: captures response body into malloc'd buffer (max_bytes). */
static uint8_t *curl_fetch_memory(const char *url, int timeout_sec, size_t max_bytes, size_t *out_len)
{
    *out_len = 0;
    if (max_bytes > MAP_MAX_BYTES)
        max_bytes = MAP_MAX_BYTES;
    int fds[2];
    if (pipe(fds) != 0)
        return NULL;

    char tbuf[16], lim[16];
    snprintf(tbuf, sizeof tbuf, "%d", timeout_sec);
    snprintf(lim, sizeof lim, "%u", MAP_MAX_BYTES);

    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return NULL;
    }
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        close(fds[1]);
        curl_silence(STDERR_FILENO);
        char *argv[] = {
            "curl", "-q", "-fsSL",
            "--proto", "=https",
            "--proto-redir", "=https",
            "--max-redirs", "3",
            "--connect-timeout", "10",
            "--max-time", tbuf,
            "--max-filesize", lim,
            "-A", "ReSettlered3-MapBrowser/1.0",
            (char *)url,
            NULL
        };
        execvp("curl", argv);
        _exit(127);
    }

    close(fds[1]);
    size_t cap = 65536, len = 0;
    uint8_t *buf = malloc(cap);
    if (!buf) {
        close(fds[0]);
        waitpid(pid, NULL, 0);
        return NULL;
    }
    for (;;) {
        if (len + 16384 >= cap) {
            if (cap >= max_bytes)
                break;
            size_t ncap = cap * 2;
            if (ncap > max_bytes)
                ncap = max_bytes;
            uint8_t *nb = realloc(buf, ncap);
            if (!nb) {
                free(buf);
                buf = NULL;
                break;
            }
            buf = nb;
            cap = ncap;
        }
        ssize_t n = read(fds[0], buf + len, cap - len - 1);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        len += (size_t)n;
    }
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (!buf || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        free(buf);
        return NULL;
    }
    buf[len] = 0;
    *out_len = len;
    return buf;
}

static bool curl_download_file(const char *url, const char *dest_path, int timeout_sec)
{
    char tmp_path[VFS_HOST_MAX];
    snprintf(tmp_path, sizeof tmp_path, "%s.tmp.%d", dest_path, (int)getpid());
    char tbuf[16], lim[16];
    snprintf(tbuf, sizeof tbuf, "%d", timeout_sec);
    snprintf(lim, sizeof lim, "%u", MAP_MAX_BYTES);

    pid_t pid = fork();
    if (pid < 0)
        return false;
    if (pid == 0) {
        curl_silence(STDOUT_FILENO);
        curl_silence(STDERR_FILENO);
        char *argv[] = {
            "curl", "-q", "-fsSL",
            "--proto", "=https",
            "--proto-redir", "=https",
            "--max-redirs", "3",
            "--connect-timeout", "10",
            "--max-time", tbuf,
            "--max-filesize", lim,
            "-A", "ReSettlered3-MapBrowser/1.0",
            "-o", tmp_path,
            (char *)url,
            NULL
        };
        execvp("curl", argv);
        _exit(127);
    }

    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        unlink(tmp_path);
        return false;
    }
    struct stat st;
    if (stat(tmp_path, &st) != 0 || st.st_size < 4096 || (uint64_t)st.st_size > MAP_MAX_BYTES) {
        unlink(tmp_path);
        return false;
    }
    if (rename(tmp_path, dest_path) != 0) {
        unlink(tmp_path);
        return false;
    }
    return true;
}

static void url_encode_path(const char *in, char *out, size_t out_sz)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t j = 0;
    for (size_t i = 0; in[i] && j + 4 < out_sz; i++) {
        unsigned char c = (unsigned char)in[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
            out[j++] = (char)c;
        } else {
            out[j++] = '%';
            out[j++] = hex[c >> 4];
            out[j++] = hex[c & 15];
        }
    }
    out[j] = 0;
}

static int cmp_map_items(const void *a, const void *b)
{
    const MapBrowserItem *ma = a, *mb = b;
    return strcasecmp(ma->name, mb->name);
}

static void populate_local_fallback_locked(void)
{
    free(mb_items);
    mb_items = NULL;
    mb_count = 0;

    const char *roots[2] = {opt.user_dir, opt.game_dir};
    MapBrowserItem *list = calloc(MAX_CATALOG_MAPS, sizeof *list);
    if (!list)
        return;
    int n = 0;
    for (int r = 0; r < 2; r++) {
        if (!roots[r] || !roots[r][0])
            continue;
        char dir[VFS_HOST_MAX];
        snprintf(dir, sizeof dir, "%s/Map/User", roots[r]);
        DIR *d = opendir(dir);
        if (!d)
            continue;
        for (struct dirent *e; (e = readdir(d)) && n < MAX_CATALOG_MAPS;) {
            if (!has_map_ext(e->d_name))
                continue;
            bool dup = false;
            for (int k = 0; k < n; k++)
                if (!strcasecmp(list[k].name, e->d_name)) {
                    dup = true;
                    break;
                }
            if (dup)
                continue;
            char full[VFS_HOST_MAX];
            snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
            struct stat st;
            if (stat(full, &st) != 0 || !S_ISREG(st.st_mode))
                continue;
            MapBrowserItem *it = &list[n++];
            snprintf(it->path, sizeof it->path, "%s", e->d_name);
            snprintf(it->name, sizeof it->name, "%s", e->d_name);
            it->size = (uint32_t)st.st_size;
            it->players = infer_players(e->d_name);
            it->installed = true;
            it->removable = (r == 0);
        }
        closedir(d);
    }
    qsort(list, (size_t)n, sizeof *list, cmp_map_items);
    mb_items = list;
    mb_count = n;
}

static void *catalog_worker(void *arg)
{
    (void)arg;
    /* Try detecting default branch (fallback: master) */
    size_t blen = 0;
    uint8_t *braw = curl_fetch_memory("https://api.github.com/repos/" MAP_REPO, 12, 512 * 1024, &blen);
    char branch[32] = "master";
    if (braw) {
        char err[128];
        Json *j = json_parse((const char *)braw, err, sizeof err);
        if (j) {
            const Json *db = json_get(j, "default_branch");
            if (db && db->type == J_STR && branch_name_ok(db->str))
                snprintf(branch, sizeof branch, "%s", db->str);
            json_free(j);
        }
        free(braw);
    }

    size_t len = 0;
    uint8_t *raw = curl_fetch_memory(MAP_API_TREE, 25, 8 * 1024 * 1024, &len);
    if (!raw) {
        pthread_mutex_lock(&mb_mu);
        mb_loading = false;
        mb_loaded = true;
        mb_offline = true;
        populate_local_fallback_locked();
        snprintf(mb_status, sizeof mb_status, "Offline: showing %d local User Map%s",
                 mb_count, mb_count == 1 ? "" : "s");
        bump_gen_locked();
        pthread_mutex_unlock(&mb_mu);
        return NULL;
    }

    char err[256];
    Json *root = json_parse((const char *)raw, err, sizeof err);
    free(raw);
    if (!root) {
        pthread_mutex_lock(&mb_mu);
        mb_loading = false;
        mb_loaded = true;
        mb_offline = true;
        populate_local_fallback_locked();
        snprintf(mb_status, sizeof mb_status, "Catalog parse error (showing %d local maps)", mb_count);
        bump_gen_locked();
        pthread_mutex_unlock(&mb_mu);
        return NULL;
    }

    const Json *tree = json_get(root, "tree");
    MapBrowserItem *list = calloc(MAX_CATALOG_MAPS, sizeof *list);
    int n = 0;
    if (tree && tree->type == J_ARR && list) {
        for (size_t i = 0; i < tree->n && n < MAX_CATALOG_MAPS; i++) {
            const Json *ent = tree->items[i];
            const Json *ty = json_get(ent, "type");
            const Json *pa = json_get(ent, "path");
            const Json *sz = json_get(ent, "size");
            if (!ty || ty->type != J_STR || strcmp(ty->str, "blob") != 0)
                continue;
            if (!pa || pa->type != J_STR || !map_rel_path_ok(pa->str))
                continue;
            const char *slash = strrchr(pa->str, '/');
            const char *base = slash ? slash + 1 : pa->str;
            MapBrowserItem *it = &list[n++];
            snprintf(it->path, sizeof it->path, "%s", pa->str);
            snprintf(it->name, sizeof it->name, "%s", base);
            it->size = sz ? (uint32_t)json_int(sz) : 0;
            it->players = infer_players(base);
        }
    }
    json_free(root);
    qsort(list, (size_t)n, sizeof *list, cmp_map_items);

    pthread_mutex_lock(&mb_mu);
    free(mb_items);
    mb_items = list;
    mb_count = n;
    snprintf(mb_branch, sizeof mb_branch, "%s", branch);
    mb_loading = false;
    mb_loaded = true;
    mb_offline = false;
    refresh_installed_flags_locked();
    int inst_n = 0;
    for (int i = 0; i < mb_count; i++)
        if (mb_items[i].installed)
            inst_n++;
    snprintf(mb_status, sizeof mb_status, "%d community maps (%d installed)  |  Type to search", mb_count, inst_n);
    bump_gen_locked();
    pthread_mutex_unlock(&mb_mu);
    return NULL;
}

typedef struct {
    int index;
    char path[256];
    char name[128];
    char branch[32];
} DownloadJob;

static void *download_one_worker(void *arg)
{
    DownloadJob *job = arg;
    char dir[VFS_HOST_MAX];
    bool ok = false;
    if (branch_name_ok(job->branch) && map_rel_path_ok(job->path) && map_file_name_ok(job->name) &&
        user_maps_dir(dir, sizeof dir)) {
        mkdir_p(dir);
        char enc[512], url[768], dest[VFS_HOST_MAX];
        url_encode_path(job->path, enc, sizeof enc);
        snprintf(url, sizeof url, "https://raw.githubusercontent.com/%s/%s/%s", MAP_REPO, job->branch, enc);
        snprintf(dest, sizeof dest, "%s/%s", dir, job->name);
        ok = curl_download_file(url, dest, 45);
    }

    pthread_mutex_lock(&mb_mu);
    if (job->index >= 0 && job->index < mb_count && !strcmp(mb_items[job->index].name, job->name)) {
        mb_items[job->index].downloading = false;
        if (ok) {
            mb_items[job->index].installed = true;
            mb_items[job->index].removable = (opt.user_dir && opt.user_dir[0]);
        }
    }
    if (ok)
        snprintf(mb_status, sizeof mb_status, "Installed %s (Scenario -> User Maps)", job->name);
    else
        snprintf(mb_status, sizeof mb_status, "Failed to download %s", job->name);
    bump_gen_locked();
    pthread_mutex_unlock(&mb_mu);
    free(job);
    return NULL;
}

static bool is_ascii_str(const char *s)
{
    for (; *s; s++)
        if ((unsigned char)*s >= 0x80)
            return false;
    return true;
}

static void *starter_pack_worker(void *arg)
{
    (void)arg;
    static const int buckets[12] = {2, 2, 2, 4, 4, 4, 6, 6, 8, 8, 10, 12};
    char dir[VFS_HOST_MAX];
    if (!user_maps_dir(dir, sizeof dir)) {
        pthread_mutex_lock(&mb_mu);
        mb_starter_busy = false;
        snprintf(mb_status, sizeof mb_status, "No writable Map/User folder configured");
        bump_gen_locked();
        pthread_mutex_unlock(&mb_mu);
        return NULL;
    }
    mkdir_p(dir);

    int picks[12];
    int npicks = 0;
    char branch[32];

    pthread_mutex_lock(&mb_mu);
    snprintf(branch, sizeof branch, "%s", mb_branch);
    for (int b = 0; b < 12 && npicks < 12; b++) {
        for (int i = 0; i < mb_count; i++) {
            if (mb_items[i].players != buckets[b])
                continue;
            if (!is_ascii_str(mb_items[i].name) || mb_items[i].size < 4096 || mb_items[i].size > 5500000u)
                continue;
            bool used = false;
            for (int k = 0; k < npicks; k++)
                if (picks[k] == i) { used = true; break; }
            if (!used) {
                picks[npicks++] = i;
                break;
            }
        }
    }
    for (int i = 0; i < mb_count && npicks < 12; i++) {
        if (!is_ascii_str(mb_items[i].name) || mb_items[i].size < 4096 || mb_items[i].size > 5500000u)
            continue;
        bool used = false;
        for (int k = 0; k < npicks; k++)
            if (picks[k] == i) { used = true; break; }
        if (!used)
            picks[npicks++] = i;
    }
    pthread_mutex_unlock(&mb_mu);

    int done = 0, ok_count = 0;
    for (int k = 0; k < npicks; k++) {
        int idx = picks[k];
        char path[256], name[128];
        bool already = false;
        pthread_mutex_lock(&mb_mu);
        if (idx >= mb_count) {
            pthread_mutex_unlock(&mb_mu);
            break;
        }
        already = mb_items[idx].installed;
        snprintf(path, sizeof path, "%s", mb_items[idx].path);
        snprintf(name, sizeof name, "%s", mb_items[idx].name);
        if (!already) {
            mb_items[idx].downloading = true;
            snprintf(mb_status, sizeof mb_status, "Starter pack (%d/%d): %s...", k + 1, npicks, name);
            bump_gen_locked();
        }
        pthread_mutex_unlock(&mb_mu);

        if (already) {
            done++;
            ok_count++;
            continue;
        }

        char enc[512], url[768], dest[VFS_HOST_MAX];
        bool ok = false;
        if (branch_name_ok(branch) && map_rel_path_ok(path) && map_file_name_ok(name)) {
            url_encode_path(path, enc, sizeof enc);
            snprintf(url, sizeof url, "https://raw.githubusercontent.com/%s/%s/%s", MAP_REPO, branch, enc);
            snprintf(dest, sizeof dest, "%s/%s", dir, name);
            ok = curl_download_file(url, dest, 45);
        }
        done++;
        if (ok)
            ok_count++;

        pthread_mutex_lock(&mb_mu);
        if (idx < mb_count && !strcmp(mb_items[idx].name, name)) {
            mb_items[idx].downloading = false;
            if (ok) {
                mb_items[idx].installed = true;
                mb_items[idx].removable = (opt.user_dir && opt.user_dir[0]);
            }
        }
        bump_gen_locked();
        pthread_mutex_unlock(&mb_mu);
    }

    pthread_mutex_lock(&mb_mu);
    mb_starter_busy = false;
    snprintf(mb_status, sizeof mb_status, "Starter pack ready: %d/%d maps installed (Scenario -> User Maps)",
             ok_count, done);
    bump_gen_locked();
    pthread_mutex_unlock(&mb_mu);
    return NULL;
}

static void spawn_detached(void *(*fn)(void *), void *arg)
{
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, fn, arg) != 0)
        free(arg);
    pthread_attr_destroy(&attr);
}

void map_browser_refresh(void)
{
    pthread_mutex_lock(&mb_mu);
    if (mb_loading) {
        pthread_mutex_unlock(&mb_mu);
        return;
    }
    mb_loading = true;
    snprintf(mb_status, sizeof mb_status, "Loading community maps from settlers-united/s3-maps...");
    bump_gen_locked();
    pthread_mutex_unlock(&mb_mu);
    spawn_detached(catalog_worker, NULL);
}

void map_browser_ensure_loaded(void)
{
    pthread_mutex_lock(&mb_mu);
    bool need = !mb_loaded && !mb_loading;
    if (!need)
        refresh_installed_flags_locked();
    pthread_mutex_unlock(&mb_mu);
    if (need)
        map_browser_refresh();
}

void map_browser_install(int index)
{
    pthread_mutex_lock(&mb_mu);
    if (index < 0 || index >= mb_count || mb_items[index].downloading || mb_items[index].installed) {
        pthread_mutex_unlock(&mb_mu);
        return;
    }
    DownloadJob *job = calloc(1, sizeof *job);
    if (!job) {
        pthread_mutex_unlock(&mb_mu);
        return;
    }
    job->index = index;
    snprintf(job->path, sizeof job->path, "%s", mb_items[index].path);
    snprintf(job->name, sizeof job->name, "%s", mb_items[index].name);
    snprintf(job->branch, sizeof job->branch, "%s", mb_branch);
    mb_items[index].downloading = true;
    snprintf(mb_status, sizeof mb_status, "Downloading %s...", job->name);
    bump_gen_locked();
    pthread_mutex_unlock(&mb_mu);
    spawn_detached(download_one_worker, job);
}

void map_browser_remove(int index)
{
    pthread_mutex_lock(&mb_mu);
    if (index < 0 || index >= mb_count || !mb_items[index].removable || !opt.user_dir ||
        !map_file_name_ok(mb_items[index].name)) {
        pthread_mutex_unlock(&mb_mu);
        return;
    }
    char path[VFS_HOST_MAX];
    snprintf(path, sizeof path, "%s/Map/User/%s", opt.user_dir, mb_items[index].name);
    if (unlink(path) == 0) {
        char name[128];
        snprintf(name, sizeof name, "%s", mb_items[index].name);
        refresh_installed_flags_locked();
        snprintf(mb_status, sizeof mb_status, "Removed %s from User Maps", name);
        bump_gen_locked();
    }
    pthread_mutex_unlock(&mb_mu);
}

void map_browser_install_starter(void)
{
    pthread_mutex_lock(&mb_mu);
    if (mb_loading || mb_starter_busy || mb_offline || mb_count == 0) {
        pthread_mutex_unlock(&mb_mu);
        return;
    }
    mb_starter_busy = true;
    snprintf(mb_status, sizeof mb_status, "Installing 12 curated starter maps...");
    bump_gen_locked();
    pthread_mutex_unlock(&mb_mu);
    spawn_detached(starter_pack_worker, NULL);
}

uint32_t map_browser_generation(void)
{
    pthread_mutex_lock(&mb_mu);
    uint32_t g = mb_gen;
    pthread_mutex_unlock(&mb_mu);
    return g;
}

int map_browser_snapshot(MapBrowserItem *out, int max_out, bool *loading, bool *offline,
                         char *status, size_t status_sz)
{
    pthread_mutex_lock(&mb_mu);
    int n = mb_count < max_out ? mb_count : max_out;
    if (out && n > 0 && mb_items)
        memcpy(out, mb_items, (size_t)n * sizeof *out);
    if (loading)
        *loading = mb_loading || mb_starter_busy;
    if (offline)
        *offline = mb_offline;
    if (status && status_sz > 0)
        snprintf(status, status_sz, "%s", mb_status);
    pthread_mutex_unlock(&mb_mu);
    return n;
}

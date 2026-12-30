#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    char *src;
    char *dst;
    uint64_t ino;
} FileTask;

typedef struct {
    FileTask *tasks;
    size_t count;
    size_t next_idx;
    unsigned long long bytes_copied;
    unsigned long long files_copied;
    int first_errno;
} WorkQueue;

static int has_embedded_nul(const unsigned char *buf, size_t len) {
    return len > 0 && memchr(buf, '\0', len) != NULL;
}

static int is_path_inside(const char *child, const char *parent) {
    size_t plen = strlen(parent);
    if (plen == 0) return 0;
    if (strcmp(child, parent) == 0) return 1;
    if (plen == 1 && parent[0] == '/') return child[0] == '/';
    return strncmp(child, parent, plen) == 0 && child[plen] == '/';
}

/* Reject copying src into itself or a subdirectory of itself. */
static int check_no_self_copy(const char *src, const char *dst) {
    char src_real[PATH_MAX];
    char dst_real[PATH_MAX];
    if (!realpath(src, src_real)) {
        return 0;
    }
    if (realpath(dst, dst_real)) {
        if (is_path_inside(dst_real, src_real)) {
            return ELOOP;
        }
        return 0;
    }
    /* dst does not exist yet: walk up to nearest existing ancestor and check prefix. */
    char probe[PATH_MAX];
    size_t dlen = strlen(dst);
    if (dlen == 0 || dlen >= sizeof(probe)) {
        return ENAMETOOLONG;
    }
    memcpy(probe, dst, dlen + 1);
    while (dlen > 0) {
        char *slash = strrchr(probe, '/');
        if (!slash) {
            if (realpath(".", dst_real) && is_path_inside(dst_real, src_real)) {
                return ELOOP;
            }
            break;
        }
        if (slash == probe) {
            probe[1] = '\0';
        } else {
            *slash = '\0';
        }
        if (realpath(probe, dst_real)) {
            if (is_path_inside(dst_real, src_real)) {
                return ELOOP;
            }
            break;
        }
        dlen = strlen(probe);
        if (dlen == 1 && probe[0] == '/') break;
    }
    return 0;
}

static int cmp_task_ino(const void *a, const void *b) {
    const FileTask *ta = (const FileTask *)a;
    const FileTask *tb = (const FileTask *)b;
    if (ta->ino < tb->ino) return -1;
    if (ta->ino > tb->ino) return 1;
    return 0;
}

static int mkdir_p(const char *path, mode_t mode) {
    char tmp[PATH_MAX];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) {
        return ENAMETOOLONG;
    }
    memcpy(tmp, path, len + 1);
    if (len > 1 && tmp[len - 1] == '/') {
        tmp[len - 1] = '\0';
    }
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return errno;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return errno;
    }
    return 0;
}

static int copy_fd_fallback(int in_fd, int out_fd, unsigned char *buf, size_t buf_sz, unsigned long long *copied) {
    for (;;) {
        ssize_t n = read(in_fd, buf, buf_sz);
        if (n < 0) {
            if (errno == EINTR) continue;
            return errno;
        }
        if (n == 0) break;
        size_t off = 0;
        while (off < (size_t)n) {
            ssize_t w = write(out_fd, buf + off, (size_t)n - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                return errno;
            }
            off += (size_t)w;
        }
        *copied += (unsigned long long)n;
    }
    return 0;
}

static int copy_one_file(const char *src, const char *dst, unsigned char *buf, size_t buf_sz, unsigned long long *copied) {
    int in_fd = open(src, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (in_fd < 0) return errno;

    struct stat st;
    if (fstat(in_fd, &st) != 0) {
        int e = errno;
        close(in_fd);
        return e;
    }
    mode_t mode = (st.st_mode & 0777) ? (st.st_mode & 0777) : 0644;

    /* O_NOFOLLOW on dst prevents following pre-planted symlinks. */
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, mode);
    if (out_fd < 0) {
        int e = errno;
        close(in_fd);
        return e;
    }

    unsigned long long total = 0;
    int rc = 0;
    if (st.st_size > 0) {
        if (st.st_size >= (off_t)(16 * 1024 * 1024)) {
            (void)posix_fadvise(in_fd, 0, st.st_size, POSIX_FADV_SEQUENTIAL);
        }
        loff_t remaining = (loff_t)st.st_size;
        while (remaining > 0) {
            ssize_t c = copy_file_range(in_fd, NULL, out_fd, NULL, (size_t)remaining, 0);
            if (c < 0) {
                int e = errno;
                if (e == EINTR) continue;
                if (e == EXDEV || e == ENOSYS || e == EINVAL || e == EOPNOTSUPP || e == EBADF) {
                    rc = copy_fd_fallback(in_fd, out_fd, buf, buf_sz, &total);
                    break;
                }
                rc = e;
                break;
            }
            if (c == 0) {
                break;
            }
            total += (unsigned long long)c;
            remaining -= (loff_t)c;
        }
    }

    /* Preserve permissions and modification timestamps on destination. */
    if (rc == 0) {
        (void)fchmod(out_fd, mode);
        struct timespec times[2];
        times[0] = st.st_atim;
        times[1] = st.st_mtim;
        (void)futimens(out_fd, times);
    }

    close(in_fd);
    if (close(out_fd) != 0 && rc == 0) {
        rc = errno;
    }
    if (rc == 0) {
        *copied = total;
    }
    return rc;
}

static void *worker_main(void *arg) {
    WorkQueue *q = (WorkQueue *)arg;
    const size_t buf_sz = 262144;
    unsigned char *buf = (unsigned char *)malloc(buf_sz);
    unsigned long long local_bytes = 0;
    unsigned long long local_files = 0;
    int local_err = 0;

    if (!buf) {
        __atomic_compare_exchange_n(&q->first_errno, &local_err, ENOMEM, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        return NULL;
    }

    for (;;) {
        size_t start = __atomic_fetch_add(&q->next_idx, 16, __ATOMIC_RELAXED);
        if (start >= q->count) break;
        size_t end = start + 16;
        if (end > q->count) end = q->count;
        for (size_t i = start; i < end; i++) {
            unsigned long long n = 0;
            int e = copy_one_file(q->tasks[i].src, q->tasks[i].dst, buf, buf_sz, &n);
            if (e != 0) {
                int expected = 0;
                __atomic_compare_exchange_n(&q->first_errno, &expected, e, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
            } else {
                local_bytes += n;
                local_files += 1;
            }
        }
    }

    free(buf);
    __atomic_fetch_add(&q->bytes_copied, local_bytes, __ATOMIC_RELAXED);
    __atomic_fetch_add(&q->files_copied, local_files, __ATOMIC_RELAXED);
    return NULL;
}

static int push_task(FileTask **arr, size_t *len, size_t *cap, const char *s, const char *d, uint64_t ino) {
    if (*len == *cap) {
        size_t ncap = (*cap == 0) ? 1024 : (*cap * 2);
        FileTask *next = (FileTask *)realloc(*arr, ncap * sizeof(FileTask));
        if (!next) return ENOMEM;
        *arr = next;
        *cap = ncap;
    }
    char *sc = strdup(s);
    char *dc = strdup(d);
    if (!sc || !dc) {
        free(sc);
        free(dc);
        return ENOMEM;
    }
    (*arr)[*len].src = sc;
    (*arr)[*len].dst = dc;
    (*arr)[*len].ino = ino;
    *len += 1;
    return 0;
}

static int walk_and_collect(
    const char *src_root,
    const char *dst_root,
    FileTask **tasks,
    size_t *tlen,
    size_t *tcap,
    unsigned long long *dirs_created
) {
    int rc = mkdir_p(dst_root, 0755);
    if (rc != 0) return rc;
    *dirs_created += 1;

    char **s_stack = NULL;
    char **d_stack = NULL;
    size_t slen = 0, scap = 64;
    s_stack = (char **)malloc(scap * sizeof(char *));
    d_stack = (char **)malloc(scap * sizeof(char *));
    if (!s_stack || !d_stack) {
        free(s_stack);
        free(d_stack);
        return ENOMEM;
    }
    s_stack[0] = strdup(src_root);
    d_stack[0] = strdup(dst_root);
    if (!s_stack[0] || !d_stack[0]) {
        free(s_stack[0]);
        free(d_stack[0]);
        free(s_stack);
        free(d_stack);
        return ENOMEM;
    }
    slen = 1;

    while (slen > 0) {
        slen -= 1;
        char *cur_s = s_stack[slen];
        char *cur_d = d_stack[slen];

        DIR *dp = opendir(cur_s);
        if (!dp) {
            rc = errno;
            free(cur_s);
            free(cur_d);
            break;
        }

        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            const char *name = de->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
                continue;
            }
            size_t sn = strlen(cur_s) + 1 + strlen(name) + 1;
            size_t dn = strlen(cur_d) + 1 + strlen(name) + 1;
            char *sp = (char *)malloc(sn);
            char *dp_path = (char *)malloc(dn);
            if (!sp || !dp_path) {
                free(sp);
                free(dp_path);
                rc = ENOMEM;
                break;
            }
            snprintf(sp, sn, "%s/%s", cur_s, name);
            snprintf(dp_path, dn, "%s/%s", cur_d, name);

            unsigned char dtype = de->d_type;
            uint64_t ino = (uint64_t)de->d_ino;
            if (dtype == DT_UNKNOWN) {
                struct stat st;
                if (lstat(sp, &st) == 0) {
                    ino = (uint64_t)st.st_ino;
                    if (S_ISDIR(st.st_mode)) dtype = DT_DIR;
                    else if (S_ISREG(st.st_mode)) dtype = DT_REG;
                    else if (S_ISLNK(st.st_mode)) dtype = DT_LNK;
                }
            }

            if (dtype == DT_DIR) {
                int mr = mkdir(dp_path, 0755);
                if (mr != 0 && errno != EEXIST) {
                    rc = errno;
                    free(sp);
                    free(dp_path);
                    break;
                }
                *dirs_created += 1;
                if (slen == scap) {
                    size_t ncap = scap * 2;
                    char **ns = (char **)realloc(s_stack, ncap * sizeof(char *));
                    char **nd = (char **)realloc(d_stack, ncap * sizeof(char *));
                    if (!ns || !nd) {
                        free(sp);
                        free(dp_path);
                        rc = ENOMEM;
                        break;
                    }
                    s_stack = ns;
                    d_stack = nd;
                    scap = ncap;
                }
                s_stack[slen] = sp;
                d_stack[slen] = dp_path;
                slen += 1;
            } else if (dtype == DT_REG) {
                int pr = push_task(tasks, tlen, tcap, sp, dp_path, ino);
                free(sp);
                free(dp_path);
                if (pr != 0) {
                    rc = pr;
                    break;
                }
            } else {
                free(sp);
                free(dp_path);
            }
        }
        closedir(dp);
        free(cur_s);
        free(cur_d);
        if (rc != 0) break;
    }

    for (size_t i = 0; i < slen; i++) {
        free(s_stack[i]);
        free(d_stack[i]);
    }
    free(s_stack);
    free(d_stack);
    return rc;
}

int bf_copy_file_cfr(const unsigned char *src, size_t src_len, const unsigned char *dst, size_t dst_len, unsigned long long *out_bytes) {
    if (has_embedded_nul(src, src_len) || has_embedded_nul(dst, dst_len)) {
        return -EINVAL;
    }
    char *s = (char *)malloc(src_len + 1);
    char *d = (char *)malloc(dst_len + 1);
    if (!s || !d) {
        free(s);
        free(d);
        return -ENOMEM;
    }
    memcpy(s, src, src_len);
    s[src_len] = '\0';
    memcpy(d, dst, dst_len);
    d[dst_len] = '\0';

    const size_t buf_sz = 262144;
    unsigned char *buf = (unsigned char *)malloc(buf_sz);
    unsigned long long copied = 0;
    int rc = buf ? copy_one_file(s, d, buf, buf_sz, &copied) : ENOMEM;
    free(buf);
    free(s);
    free(d);
    if (rc != 0) return -rc;
    if (out_bytes) *out_bytes = copied;
    return 0;
}

int bf_copy_tree_mt(
    const unsigned char *src,
    size_t src_len,
    const unsigned char *dst,
    size_t dst_len,
    int threads,
    unsigned long long *out_files,
    unsigned long long *out_dirs,
    unsigned long long *out_bytes
) {
    if (has_embedded_nul(src, src_len) || has_embedded_nul(dst, dst_len)) {
        return -EINVAL;
    }
    char *s = (char *)malloc(src_len + 1);
    char *d = (char *)malloc(dst_len + 1);
    if (!s || !d) {
        free(s);
        free(d);
        return -ENOMEM;
    }
    memcpy(s, src, src_len);
    s[src_len] = '\0';
    memcpy(d, dst, dst_len);
    d[dst_len] = '\0';

    int self_rc = check_no_self_copy(s, d);
    if (self_rc != 0) {
        free(s);
        free(d);
        return -self_rc;
    }

    struct stat st;
    if (lstat(s, &st) != 0) {
        int e = errno;
        free(s);
        free(d);
        return -e;
    }
    if (!S_ISDIR(st.st_mode)) {
        unsigned long long copied = 0;
        const size_t buf_sz = 262144;
        unsigned char *buf = (unsigned char *)malloc(buf_sz);
        int rc = buf ? copy_one_file(s, d, buf, buf_sz, &copied) : ENOMEM;
        free(buf);
        free(s);
        free(d);
        if (rc != 0) return -rc;
        if (out_files) *out_files = 1;
        if (out_dirs) *out_dirs = 0;
        if (out_bytes) *out_bytes = copied;
        return 0;
    }

    FileTask *tasks = NULL;
    size_t tlen = 0, tcap = 0;
    unsigned long long dirs_created = 0;
    int rc = walk_and_collect(s, d, &tasks, &tlen, &tcap, &dirs_created);
    free(s);
    free(d);
    if (rc != 0) {
        for (size_t i = 0; i < tlen; i++) {
            free(tasks[i].src);
            free(tasks[i].dst);
        }
        free(tasks);
        return -rc;
    }

    /* Sort by inode for more sequential disk reads on large batches. */
    if (tlen > 1) {
        qsort(tasks, tlen, sizeof(FileTask), cmp_task_ino);
    }

    if (threads < 1) threads = 4;
    if (threads > 8) threads = 8;
    if (tlen < 2) {
        threads = 1;
    } else if (tlen < 32) {
        /* Still parallelize when copying large files (e.g. 4 x 16 MiB). */
        unsigned long long est_bytes = 0;
        for (size_t i = 0; i < tlen; i++) {
            struct stat fst;
            if (lstat(tasks[i].src, &fst) == 0 && fst.st_size > 0) {
                est_bytes += (unsigned long long)fst.st_size;
            }
        }
        if (est_bytes < 4ULL * 1024ULL * 1024ULL) {
            threads = 1;
        } else if ((size_t)threads > tlen) {
            threads = (int)tlen;
        }
    }

    WorkQueue q;
    q.tasks = tasks;
    q.count = tlen;
    q.next_idx = 0;
    q.bytes_copied = 0;
    q.files_copied = 0;
    q.first_errno = 0;

    if (threads == 1) {
        worker_main(&q);
    } else {
        pthread_t th[8];
        int started = 0;
        for (int i = 0; i < threads; i++) {
            if (pthread_create(&th[started], NULL, worker_main, &q) == 0) {
                started += 1;
            }
        }
        if (started == 0) {
            /* Graceful fallback if OS refuses thread creation. */
            worker_main(&q);
        } else {
            for (int i = 0; i < started; i++) {
                pthread_join(th[i], NULL);
            }
        }
    }

    for (size_t i = 0; i < tlen; i++) {
        free(tasks[i].src);
        free(tasks[i].dst);
    }
    free(tasks);

    if (q.first_errno != 0) return -q.first_errno;
    if (out_files) *out_files = q.files_copied;
    if (out_dirs) *out_dirs = dirs_created;
    if (out_bytes) *out_bytes = q.bytes_copied;
    return 0;
}

/* ---------- Parallel recursive remove_tree (never follows symlinks) ---------- */

typedef struct {
    char **items;
    size_t len;
    size_t cap;
} StrList;

typedef struct {
    StrList *files;
    size_t next_idx;
    int first_errno;
} RmQueue;

static int strlist_push(StrList *list, const char *s) {
    if (list->len == list->cap) {
        size_t ncap = (list->cap == 0) ? 1024 : (list->cap * 2);
        char **next = (char **)realloc(list->items, ncap * sizeof(char *));
        if (!next) return ENOMEM;
        list->items = next;
        list->cap = ncap;
    }
    char *cp = strdup(s);
    if (!cp) return ENOMEM;
    list->items[list->len++] = cp;
    return 0;
}

static void strlist_free(StrList *list) {
    for (size_t i = 0; i < list->len; i++) {
        free(list->items[i]);
    }
    free(list->items);
    list->items = NULL;
    list->len = 0;
    list->cap = 0;
}

static void *rm_worker(void *arg) {
    RmQueue *q = (RmQueue *)arg;
    for (;;) {
        size_t start = __atomic_fetch_add(&q->next_idx, 32, __ATOMIC_RELAXED);
        if (start >= q->files->len) break;
        size_t end = start + 32;
        if (end > q->files->len) end = q->files->len;
        for (size_t i = start; i < end; i++) {
            if (unlink(q->files->items[i]) != 0 && errno != ENOENT) {
                int expected = 0;
                __atomic_compare_exchange_n(&q->first_errno, &expected, errno, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
            }
        }
    }
    return NULL;
}

int bf_remove_tree_mt(const unsigned char *path, size_t path_len, int threads) {
    if (has_embedded_nul(path, path_len)) return -EINVAL;
    char *root = (char *)malloc(path_len + 1);
    if (!root) return -ENOMEM;
    memcpy(root, path, path_len);
    root[path_len] = '\0';

    struct stat st;
    if (lstat(root, &st) != 0) {
        int e = errno;
        free(root);
        if (e == ENOENT) return 0;
        return -e;
    }
    if (!S_ISDIR(st.st_mode)) {
        int rc = (unlink(root) != 0 && errno != ENOENT) ? errno : 0;
        free(root);
        return -rc;
    }

    StrList files = {0}, dirs = {0}, stack = {0};
    int rc = strlist_push(&stack, root);
    free(root);
    if (rc != 0) {
        strlist_free(&stack);
        return -rc;
    }

    while (stack.len > 0) {
        char *cur = stack.items[--stack.len];
        rc = strlist_push(&dirs, cur);
        if (rc != 0) {
            free(cur);
            break;
        }
        DIR *dp = opendir(cur);
        if (!dp) {
            int e = errno;
            free(cur);
            if (e != ENOENT) {
                rc = e;
                break;
            }
            continue;
        }
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            const char *name = de->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
                continue;
            }
            size_t flen = strlen(cur) + 1 + strlen(name) + 1;
            char *full = (char *)malloc(flen);
            if (!full) {
                rc = ENOMEM;
                break;
            }
            snprintf(full, flen, "%s/%s", cur, name);
            unsigned char dtype = de->d_type;
            if (dtype == DT_UNKNOWN) {
                struct stat cst;
                if (lstat(full, &cst) == 0) {
                    if (S_ISDIR(cst.st_mode)) dtype = DT_DIR;
                    else dtype = DT_REG;
                }
            }
            if (dtype == DT_DIR) {
                rc = strlist_push(&stack, full);
            } else {
                rc = strlist_push(&files, full);
            }
            free(full);
            if (rc != 0) break;
        }
        closedir(dp);
        free(cur);
        if (rc != 0) break;
    }

    if (rc == 0 && files.len > 0) {
        if (threads < 1) threads = 4;
        if (threads > 8) threads = 8;
        if (files.len < 64) threads = 1;
        RmQueue q;
        q.files = &files;
        q.next_idx = 0;
        q.first_errno = 0;
        if (threads == 1) {
            rm_worker(&q);
        } else {
            pthread_t th[8];
            int started = 0;
            for (int i = 0; i < threads; i++) {
                if (pthread_create(&th[started], NULL, rm_worker, &q) == 0) {
                    started += 1;
                }
            }
            if (started == 0) {
                rm_worker(&q);
            } else {
                for (int i = 0; i < started; i++) {
                    pthread_join(th[i], NULL);
                }
            }
        }
        rc = q.first_errno;
    }

    /* Remove directories strictly bottom-up (reverse BFS/DFS order). */
    if (rc == 0) {
        for (size_t i = dirs.len; i > 0; i--) {
            if (rmdir(dirs.items[i - 1]) != 0 && errno != ENOENT) {
                rc = errno;
                break;
            }
        }
    }

    strlist_free(&files);
    strlist_free(&dirs);
    strlist_free(&stack);
    return -rc;
}

/* ---------- Fast unsorted readdir + strstr search ---------- */

int bf_search_tree_fast(
    const unsigned char *root_ptr,
    size_t root_len,
    const unsigned char *query_ptr,
    size_t query_len,
    unsigned long long limit,
    unsigned char *out_buf,
    size_t out_cap,
    unsigned long long *out_hits,
    unsigned long long *out_written
) {
    if (has_embedded_nul(root_ptr, root_len) || has_embedded_nul(query_ptr, query_len)) {
        return -EINVAL;
    }
    char *root = (char *)malloc(root_len + 1);
    char *query = (char *)malloc(query_len + 1);
    if (!root || !query) {
        free(root);
        free(query);
        return -ENOMEM;
    }
    memcpy(root, root_ptr, root_len);
    root[root_len] = '\0';
    memcpy(query, query_ptr, query_len);
    query[query_len] = '\0';

    StrList stack = {0};
    int rc = strlist_push(&stack, root);
    free(root);
    if (rc != 0) {
        free(query);
        strlist_free(&stack);
        return -rc;
    }

    unsigned long long hits = 0;
    size_t written = 0;

    while (stack.len > 0) {
        if (limit > 0 && hits >= limit) break;
        char *cur = stack.items[--stack.len];
        DIR *dp = opendir(cur);
        if (!dp) {
            free(cur);
            continue;
        }
        size_t cur_len = strlen(cur);
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            const char *name = de->d_name;
            if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
                continue;
            }
            unsigned char dtype = de->d_type;
            int is_dir = (dtype == DT_DIR);
            int is_match = (query_len == 0) || (strstr(name, query) != NULL);

            if (!is_dir && !is_match && dtype != DT_UNKNOWN) {
                continue;
            }
            size_t nlen = strlen(name);
            size_t flen = cur_len + 1 + nlen;
            char *full = (char *)malloc(flen + 1);
            if (!full) {
                rc = ENOMEM;
                break;
            }
            memcpy(full, cur, cur_len);
            full[cur_len] = '/';
            memcpy(full + cur_len + 1, name, nlen);
            full[flen] = '\0';

            if (dtype == DT_UNKNOWN) {
                struct stat cst;
                if (lstat(full, &cst) == 0 && S_ISDIR(cst.st_mode)) {
                    is_dir = 1;
                }
            }
            if (is_match) {
                hits += 1;
                if (out_buf && written + flen + 1 <= out_cap) {
                    memcpy(out_buf + written, full, flen);
                    out_buf[written + flen] = '\n';
                }
                written += flen + 1;
                if (limit > 0 && hits >= limit) {
                    free(full);
                    break;
                }
            }
            if (is_dir) {
                rc = strlist_push(&stack, full);
            }
            free(full);
            if (rc != 0) break;
        }
        closedir(dp);
        free(cur);
        if (rc != 0) break;
    }

    free(query);
    strlist_free(&stack);
    if (rc != 0) return -rc;
    if (out_hits) *out_hits = hits;
    if (out_written) *out_written = (unsigned long long)written;
    return 0;
}

static unsigned long long g_tmp_seq = 0;

/* Atomic write immune to predictable temp-file symlink TOCTOU (CVE-2026-152624 class).
 * Uses O_CREAT|O_EXCL|O_NOFOLLOW with PID + monotonic timestamp + atomic counter suffix. */
int bf_atomic_write_nofollow(
    const unsigned char *path_ptr, size_t path_len,
    const unsigned char *data_ptr, size_t data_len
) {
    if (!path_ptr || path_len == 0 || path_len >= PATH_MAX) {
        return -EINVAL;
    }
    if (has_embedded_nul(path_ptr, path_len)) {
        return -EINVAL;
    }
    char target[PATH_MAX];
    memcpy(target, path_ptr, path_len);
    target[path_len] = '\0';

    /* Refuse to replace a symlink destination via atomic write if target is already a symlink. */
    struct stat tst;
    if (lstat(target, &tst) == 0 && S_ISLNK(tst.st_mode)) {
        return -ELOOP;
    }

    int fd = -1;
    char tmp[PATH_MAX + 64];
    int created = 0;
    for (int attempt = 0; attempt < 16; attempt++) {
        unsigned long long seq = __atomic_add_fetch(&g_tmp_seq, 1, __ATOMIC_RELAXED);
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = 0;
        (void)clock_gettime(CLOCK_MONOTONIC, &ts);
        unsigned long long nonce = ((unsigned long long)ts.tv_sec << 20) ^ (unsigned long long)ts.tv_nsec ^ (seq * 0x9e3779b97f4a7c15ULL);
        int n = snprintf(tmp, sizeof(tmp), "%s.bf-%ld-%llx.tmp", target, (long)getpid(), nonce);
        if (n <= 0 || (size_t)n >= sizeof(tmp)) {
            return -ENAMETOOLONG;
        }
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (fd >= 0) {
            created = 1;
            break;
        }
        if (errno != EEXIST) {
            return -errno;
        }
    }
    if (!created) {
        return -EEXIST;
    }

    int rc = 0;
    size_t off = 0;
    while (off < data_len) {
        ssize_t w = write(fd, data_ptr + off, data_len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            rc = errno;
            break;
        }
        off += (size_t)w;
    }
    if (rc == 0 && fsync(fd) != 0) {
        rc = errno;
    }
    if (close(fd) != 0 && rc == 0) {
        rc = errno;
    }
    if (rc != 0) {
        (void)unlink(tmp);
        return -rc;
    }
    if (rename(tmp, target) != 0) {
        rc = errno;
        (void)unlink(tmp);
        return -rc;
    }
    return 0;
}

int bf_now_iso8601(unsigned char *out_buf, size_t out_cap, unsigned long long *out_len) {
    if (!out_buf || out_cap < 20) {
        return -EINVAL;
    }
    time_t now = time(NULL);
    struct tm gtm;
    if (!gmtime_r(&now, &gtm)) {
        return -EIO;
    }
    size_t n = strftime((char *)out_buf, out_cap, "%Y-%m-%dT%H:%M:%S", &gtm);
    if (n == 0) {
        return -EINVAL;
    }
    if (out_len) *out_len = (unsigned long long)n;
    return 0;
}

int bf_reveal_file(const unsigned char *path_ptr, size_t path_len) {
    (void)path_ptr;
    (void)path_len;
    return -ENOSYS;
}

int bf_pick_folder(unsigned char *out_buf, size_t out_cap, unsigned long long *out_len) {
    (void)out_buf;
    (void)out_cap;
    if (out_len) *out_len = 0;
    return -ENOSYS;
}

int bf_open_file(const unsigned char *path_ptr, size_t path_len) {
    (void)path_ptr; (void)path_len;
    return -ENOSYS;
}

int bf_drive_info(
    const unsigned char *root_ptr, size_t root_len,
    unsigned char *label_buf, size_t label_cap,
    unsigned long long *out_label_len,
    unsigned long long *out_free_bytes,
    unsigned long long *out_total_bytes
) {
    (void)root_ptr; (void)root_len; (void)label_buf; (void)label_cap;
    if (out_label_len) *out_label_len = 0;
    if (out_free_bytes) *out_free_bytes = 0;
    if (out_total_bytes) *out_total_bytes = 0;
    return -ENOSYS;
}

int bf_read_head_bytes(
    const unsigned char *path_ptr, size_t path_len,
    unsigned long long max_bytes,
    unsigned char *out_buf, size_t out_cap,
    unsigned long long *out_len
) {
    (void)path_ptr; (void)path_len; (void)max_bytes; (void)out_buf; (void)out_cap;
    if (out_len) *out_len = 0;
    return -ENOSYS;
}

int bf_wsl_distros(unsigned char *out_buf, size_t out_cap, unsigned long long *out_len) {
    (void)out_buf; (void)out_cap;
    if (out_len) *out_len = 0;
    return -ENOSYS;
}

int bf_open_terminal(const unsigned char *dir_ptr, size_t dir_len) {
    (void)dir_ptr; (void)dir_len;
    return -ENOSYS;
}

int bf_copy_text(const unsigned char *text_ptr, size_t text_len) {
    (void)text_ptr; (void)text_len;
    return -ENOSYS;
}

int bf_format_mtime(long long mtime_ns, unsigned char *out_buf, size_t out_cap, unsigned long long *out_len) {
    (void)mtime_ns; (void)out_buf; (void)out_cap;
    if (out_len) *out_len = 0;
    return -ENOSYS;
}

int bf_file_thumbnail_rgba(
    const unsigned char *path, size_t path_len, unsigned int max_px,
    unsigned char *out_rgba, size_t out_cap, unsigned int *out_w, unsigned int *out_h
) {
    (void)path; (void)path_len; (void)max_px; (void)out_rgba; (void)out_cap;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    return -ENOSYS;
}

int bf_preview_host_sync(
    const unsigned char *path, size_t path_len, int show,
    int top_pt, int right_inset_pt, int width_pt, int bottom_pt
) {
    (void)path; (void)path_len; (void)show;
    (void)top_pt; (void)right_inset_pt; (void)width_pt; (void)bottom_pt;
    return -ENOSYS;
}

int bf_du_start_slot(int slot_id, const unsigned char *root, size_t root_len) {
    (void)slot_id; (void)root; (void)root_len; return -ENOSYS;
}
int bf_du_cancel_slot(int slot_id) { (void)slot_id; return -ENOSYS; }
int bf_du_poll_slot(int slot_id, int *out_running, unsigned long long *out_files, unsigned long long *out_dirs, unsigned long long *out_bytes, unsigned char *out_buf, size_t out_cap, unsigned long long *out_written) {
    (void)slot_id; (void)out_buf; (void)out_cap;
    if (out_running) *out_running = 0;
    if (out_files) *out_files = 0;
    if (out_dirs) *out_dirs = 0;
    if (out_bytes) *out_bytes = 0;
    if (out_written) *out_written = 0;
    return -ENOSYS;
}

int bf_pdf_render_page_rgba(
    const unsigned char *path, size_t path_len, unsigned int page_ix, unsigned int max_px,
    unsigned char *out_rgba, size_t out_cap, unsigned int *out_w, unsigned int *out_h, unsigned int *out_pages
) {
    (void)path; (void)path_len; (void)page_ix; (void)max_px; (void)out_rgba; (void)out_cap;
    if (out_w) *out_w = 0; if (out_h) *out_h = 0; if (out_pages) *out_pages = 0;
    return -ENOSYS;
}
int bf_win_reg_flags(int *out_startup, int *out_ctxmenu) {
    if (out_startup) *out_startup = 0; if (out_ctxmenu) *out_ctxmenu = 0; return -ENOSYS;
}
int bf_win_set_startup(int enable) { (void)enable; return -ENOSYS; }
int bf_win_set_ctxmenu(int enable) { (void)enable; return -ENOSYS; }
int bf_win_set_default_fm(int enable) { (void)enable; return -ENOSYS; }
int bf_video_host_sync(const unsigned char *p, size_t l, int s, int w, int h) { (void)p;(void)l;(void)s;(void)w;(void)h; return -ENOSYS; }
int bf_video_control(int cmd) { (void)cmd; return -ENOSYS; }
int bf_video_poll(int *pl, int *mu, int *lo, long long *po, long long *du) {
    if (pl) *pl=0; if (mu) *mu=0; if (lo) *lo=0; if (po) *po=0; if (du) *du=0; return -ENOSYS;
}
int bf_media_metadata(const unsigned char *p, size_t l, unsigned char *b, size_t c, unsigned long long *ol) {
    (void)p;(void)l;(void)b;(void)c; if (ol) *ol=0; return -ENOSYS;
}
int bf_trash_to_recycle_bin(const unsigned char *p, size_t l) { (void)p;(void)l; return -ENOSYS; }
int bf_startup_arg(unsigned char *b, size_t c, unsigned long long *ol) { (void)b;(void)c; if (ol) *ol=0; return -ENOSYS; }
int bf_ipc_try_forward_or_host(const unsigned char *p, size_t l) { (void)p;(void)l; return 0; }
int bf_ipc_poll_open(unsigned char *b, size_t c, unsigned long long *ol) { (void)b;(void)c; if (ol) *ol=0; return 0; }
int bf_clipboard_copy_file(const unsigned char *p, size_t l) { (void)p;(void)l; return -ENOSYS; }
int bf_clipboard_paste_files(const unsigned char *d, size_t l, unsigned int *oc) { (void)d;(void)l; if (oc) *oc=0; return -ENOSYS; }
int bf_mft_probe_drive(const unsigned char *d, size_t l, unsigned long long *or_, int *os) {
    (void)d;(void)l; if (or_) *or_=0; if (os) *os=0; return -ENOSYS;
}


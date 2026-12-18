#define _DEFAULT_SOURCE
#include "copy.h"
#include "fs.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHUNK (64 * 1024)

void copy_init(CopyJob *job)
{
    memset(job, 0, sizeof *job);
    pthread_mutex_init(&job->lock, NULL);
}

void copy_destroy(CopyJob *job)
{
    pthread_mutex_destroy(&job->lock);
}

static int cancelled(CopyJob *job)
{
    pthread_mutex_lock(&job->lock);
    int c = job->cancel;
    pthread_mutex_unlock(&job->lock);
    return c;
}

static void add_progress(CopyJob *job, off_t n)
{
    pthread_mutex_lock(&job->lock);
    job->copied += n;
    pthread_mutex_unlock(&job->lock);
}

static off_t tree_size(const char *path)
{
    struct stat st;
    if (lstat(path, &st) < 0) return 0;
    if (S_ISREG(st.st_mode)) return st.st_size;
    if (!S_ISDIR(st.st_mode)) return 0;

    FileEntry *list;
    size_t n;
    if (fs_read_dir(path, &list, &n) < 0) return 0;

    off_t sum = 0;
    for (size_t i = 0; i < n; i++) {
        if (strcmp(list[i].name, "..") == 0) continue;
        if (list[i].type == FT_REGULAR) {
            sum += list[i].size;
        } else if (list[i].type == FT_DIRECTORY) {
            char *child = fs_join(path, list[i].name);
            if (child) {
                sum += tree_size(child);
                free(child);
            }
        }
    }
    fs_free_entries(list, n);
    return sum;
}

static int copy_file(CopyJob *job, const char *src, const char *dst, mode_t mode)
{
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;

    int out = open(dst, O_WRONLY | O_CREAT | O_EXCL, mode & 07777);
    if (out < 0) {
        int e = errno;
        close(in);
        errno = e;
        return -1;
    }

    char *buf = malloc(CHUNK);
    if (!buf) {
        close(in);
        close(out);
        unlink(dst);
        errno = ENOMEM;
        return -1;
    }

    int rc = 0;
    for (;;) {
        if (cancelled(job)) {
            errno = ECANCELED;
            rc = -1;
            break;
        }

        ssize_t r = read(in, buf, CHUNK);
        if (r < 0) {
            if (errno == EINTR) continue;
            rc = -1;
            break;
        }
        if (r == 0) break;

        ssize_t off = 0;
        while (off < r) {
            ssize_t w = write(out, buf + off, (size_t)(r - off));
            if (w < 0) {
                if (errno == EINTR) continue;
                rc = -1;
                break;
            }
            off += w;
        }
        if (rc < 0) break;

        add_progress(job, r);
    }

    int e = errno;
    free(buf);
    close(in);
    if (close(out) < 0 && rc == 0) {
        rc = -1;
        e = errno;
    }
    if (rc < 0) {
        unlink(dst);
        errno = e;
    }
    return rc;
}

static int copy_tree(CopyJob *job, const char *src, const char *dst)
{
    struct stat st;
    if (lstat(src, &st) < 0) return -1;

    if (S_ISREG(st.st_mode))
        return copy_file(job, src, dst, st.st_mode);

    if (S_ISLNK(st.st_mode)) {
        char target[PATH_MAX];
        ssize_t n = readlink(src, target, sizeof target - 1);
        if (n < 0) return -1;
        target[n] = '\0';
        return symlink(target, dst);
    }

    if (!S_ISDIR(st.st_mode)) return 0;

    if (mkdir(dst, (st.st_mode & 07777) | S_IRWXU) < 0) return -1;

    FileEntry *list;
    size_t n;
    if (fs_read_dir(src, &list, &n) < 0) return -1;

    int rc = 0;
    for (size_t i = 0; i < n && rc == 0; i++) {
        if (strcmp(list[i].name, "..") == 0) continue;
        if (cancelled(job)) {
            errno = ECANCELED;
            rc = -1;
            break;
        }

        char *s = fs_join(src, list[i].name);
        char *d = fs_join(dst, list[i].name);
        if (!s || !d) {
            errno = ENOMEM;
            rc = -1;
        } else {
            rc = copy_tree(job, s, d);
        }
        free(s);
        free(d);
    }

    int e = errno;
    fs_free_entries(list, n);
    errno = e;

    if (rc < 0) return -1;
    return chmod(dst, st.st_mode & 07777);
}

static void *copy_thread(void *arg)
{
    CopyJob *job = arg;
    int rc = 0, err = 0;

    if (job->is_move) {
        if (rename(job->src, job->dst) == 0) goto done;
        if (errno != EXDEV) {
            err = errno;
            rc = -1;
            goto done;
        }
    }

    off_t total = tree_size(job->src);
    pthread_mutex_lock(&job->lock);
    job->total = total;
    pthread_mutex_unlock(&job->lock);

    rc  = copy_tree(job, job->src, job->dst);
    err = errno;

    if (rc < 0) {
        fs_delete(job->dst);
        goto done;
    }

    if (job->is_move && fs_delete(job->src) < 0) {
        err = errno;
        rc = -1;
        snprintf(job->message, sizeof job->message,
                 "Copied, but the source could not be deleted: %s", strerror(err));
    }

done:
    pthread_mutex_lock(&job->lock);
    job->error = (rc < 0) ? err : 0;
    job->finished = 1;
    pthread_mutex_unlock(&job->lock);
    return NULL;
}

int copy_start(CopyJob *job, const char *src_dir, const char *name, const char *dst_dir, int is_move)
{
    job->message[0] = '\0';

    if (job->active) {
        snprintf(job->message, sizeof job->message, "Another copy is still running");
        return -1;
    }
    if (strcmp(src_dir, dst_dir) == 0) {
        snprintf(job->message, sizeof job->message, "Source and destination are the same folder");
        return -1;
    }

    char *src = fs_join(src_dir, name);
    char *dst = fs_join(dst_dir, name);
    if (!src || !dst) {
        free(src);
        free(dst);
        snprintf(job->message, sizeof job->message, "%s", strerror(ENOMEM));
        return -1;
    }
    snprintf(job->src, sizeof job->src, "%s", src);
    snprintf(job->dst, sizeof job->dst, "%s", dst);
    free(src);
    free(dst);

    struct stat st;
    if (lstat(job->src, &st) < 0) {
        snprintf(job->message, sizeof job->message, "%s", strerror(errno));
        return -1;
    }

    if (S_ISDIR(st.st_mode)) {
        size_t l = strlen(job->src);
        if (strncmp(dst_dir, job->src, l) == 0 && (dst_dir[l] == '\0' || dst_dir[l] == '/')) {
            snprintf(job->message, sizeof job->message, "A folder cannot be copied into itself");
            return -1;
        }
    }

    if (lstat(job->dst, &st) == 0) {
        snprintf(job->message, sizeof job->message,
                 "\"%.200s\" already exists in the destination", name);
        return -1;
    }

    snprintf(job->name, sizeof job->name, "%s", name);
    job->is_move  = is_move;
    job->cancel   = 0;
    job->finished = 0;
    job->error    = 0;
    job->total    = 0;
    job->copied   = 0;

    if (pthread_create(&job->thread, NULL, copy_thread, job) != 0) {
        snprintf(job->message, sizeof job->message, "Could not start the copy thread");
        return -1;
    }
    job->active = 1;
    return 0;
}

void copy_status(CopyJob *job, off_t *copied, off_t *total, int *finished)
{
    pthread_mutex_lock(&job->lock);
    *copied   = job->copied;
    *total    = job->total;
    *finished = job->finished;
    pthread_mutex_unlock(&job->lock);
}

void copy_cancel(CopyJob *job)
{
    pthread_mutex_lock(&job->lock);
    job->cancel = 1;
    pthread_mutex_unlock(&job->lock);
}

int copy_finish(CopyJob *job)
{
    pthread_join(job->thread, NULL);
    job->active = 0;

    if (job->error == ECANCELED) return 1;
    if (job->error) {
        if (job->message[0] == '\0')
            snprintf(job->message, sizeof job->message, "%s failed: %s",
                     job->is_move ? "Move" : "Copy", strerror(job->error));
        return -1;
    }
    return 0;
}

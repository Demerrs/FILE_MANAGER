#ifndef COPY_H
#define COPY_H

#include <limits.h>
#include <pthread.h>
#include <sys/types.h>

typedef struct {
    pthread_t       thread;
    pthread_mutex_t lock;
    int   active;
    int   finished;
    int   cancel;
    int   is_move;
    int   error;
    off_t total;
    off_t copied;
    char  src[PATH_MAX];
    char  dst[PATH_MAX];
    char  name[NAME_MAX + 1];
    char  message[256];
} CopyJob;

void copy_init(CopyJob *job);
void copy_destroy(CopyJob *job);
int  copy_start(CopyJob *job, const char *src_dir, const char *name, const char *dst_dir, int is_move);
void copy_status(CopyJob *job, off_t *copied, off_t *total, int *finished);
void copy_cancel(CopyJob *job);
int  copy_finish(CopyJob *job);

#endif

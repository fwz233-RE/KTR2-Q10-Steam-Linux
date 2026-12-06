/*
 * libktr2_sysvipc.so — Process-shared System V IPC (sem + shm) shim over
 * /dev/shm + robust futex pthread_mutex/cond for Android GKI kernels built
 * with CONFIG_SYSVIPC=n (such as Q10/MT6878 6.1.25-android14-11).
 *
 * Used via LD_PRELOAD by gamescope, Xwayland, native ARM64 Steam/CEF, and ALSA.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define KTR2_IPC_DIR "/dev/shm/ktr2-sysvipc"
#define KTR2_SEM_MAGIC 0x4B54534Du /* "KTSM" */
#define KTR2_SHM_MAGIC 0x4B545348u /* "KTSH" */
#define KTR2_MAX_SEMS 64
#define KTR2_MAX_ATTACH 256
#define KTR2_MAX_UNDO 128

/* glibc defines union semun only if user defines it */
union ktr2_semun {
    int val;
    struct semid_ds *buf;
    unsigned short *array;
    struct seminfo *__buf;
};

struct ktr2_sem_set {
    uint32_t magic;
    uint32_t version;
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    key_t key;
    int id;
    int nsems;
    int mode;
    uid_t uid;
    gid_t gid;
    int removed;
    time_t otime;
    time_t ctime;
    int vals[KTR2_MAX_SEMS];
    pid_t pids[KTR2_MAX_SEMS];
    int ncnt[KTR2_MAX_SEMS];
    int zcnt[KTR2_MAX_SEMS];
};

struct ktr2_shm_meta {
    uint32_t magic;
    key_t key;
    int id;
    size_t size;
    int mode;
    uid_t uid;
    gid_t gid;
    pid_t cpid;
    pid_t lpid;
    int nattch;
    int removed;
    time_t atime;
    time_t dtime;
    time_t ctime;
};

struct ktr2_attach {
    void *addr;
    size_t size;
    int shmid;
    int in_use;
};

struct ktr2_undo_entry {
    int semid;
    unsigned short sem_num;
    int adj;
    int in_use;
};

static pthread_mutex_t g_local_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct ktr2_attach g_attaches[KTR2_MAX_ATTACH];
static struct ktr2_undo_entry g_undos[KTR2_MAX_UNDO];
static int g_atexit_registered = 0;

static int ensure_ipc_dir(void) {
    struct stat st;
    if (stat(KTR2_IPC_DIR, &st) == 0 && S_ISDIR(st.st_mode))
        return 0;
    mode_t old = umask(0);
    int rc = mkdir(KTR2_IPC_DIR, 0777);
    if (rc == 0)
        chmod(KTR2_IPC_DIR, 0777);
    umask(old);
    if (rc < 0 && errno != EEXIST)
        return -1;
    return 0;
}

static int alloc_next_id(const char *kind) {
    char path[128];
    snprintf(path, sizeof(path), "%s/.seq_%s", KTR2_IPC_DIR, kind);
    mode_t old = umask(0);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    umask(old);
    if (fd < 0)
        return -1;

    struct flock fl = {
        .l_type = F_WRLCK,
        .l_whence = SEEK_SET,
        .l_start = 0,
        .l_len = 0,
    };
    while (fcntl(fd, F_SETLKW, &fl) < 0) {
        if (errno != EINTR) {
            close(fd);
            return -1;
        }
    }

    int cur = 1000;
    char buf[32];
    ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
    if (n > 0) {
        buf[n] = '\0';
        int parsed = atoi(buf);
        if (parsed >= 1000 && parsed < INT_MAX - 10)
            cur = parsed + 1;
    }
    int len = snprintf(buf, sizeof(buf), "%d\n", cur);
    if (ftruncate(fd, 0) == 0) {
        (void)pwrite(fd, buf, (size_t)len, 0);
    }

    fl.l_type = F_UNLCK;
    (void)fcntl(fd, F_SETLK, &fl);
    close(fd);
    return cur;
}

static int lock_sem_set(struct ktr2_sem_set *s) {
    int rc = pthread_mutex_lock(&s->mtx);
    if (rc == EOWNERDEAD) {
        pthread_mutex_consistent(&s->mtx);
        return 0;
    }
    return rc;
}

#define KTR2_SEM_CACHE_SIZE 64
struct ktr2_sem_cache_entry {
    int semid;
    struct ktr2_sem_set *ptr;
};
static struct ktr2_sem_cache_entry g_sem_cache[KTR2_SEM_CACHE_SIZE];

static struct ktr2_sem_set *map_sem_set(int semid) {
    if (semid <= 0) {
        errno = EINVAL;
        return NULL;
    }
    pthread_mutex_lock(&g_local_mtx);
    for (int i = 0; i < KTR2_SEM_CACHE_SIZE; i++) {
        if (g_sem_cache[i].semid == semid && g_sem_cache[i].ptr != NULL) {
            struct ktr2_sem_set *cached = g_sem_cache[i].ptr;
            if (!cached->removed && cached->magic == KTR2_SEM_MAGIC) {
                pthread_mutex_unlock(&g_local_mtx);
                return cached;
            }
            munmap(cached, sizeof(*cached));
            g_sem_cache[i].semid = 0;
            g_sem_cache[i].ptr = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_local_mtx);

    char path[128];
    snprintf(path, sizeof(path), "%s/sem_%d", KTR2_IPC_DIR, semid);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        errno = EINVAL;
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) < 0 || (size_t)st.st_size < sizeof(struct ktr2_sem_set)) {
        close(fd);
        errno = EINVAL;
        return NULL;
    }
    struct ktr2_sem_set *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (s == MAP_FAILED) {
        errno = EINVAL;
        return NULL;
    }
    if (s->magic != KTR2_SEM_MAGIC) {
        munmap(s, sizeof(*s));
        errno = EINVAL;
        return NULL;
    }
    pthread_mutex_lock(&g_local_mtx);
    int slot = -1;
    for (int i = 0; i < KTR2_SEM_CACHE_SIZE; i++) {
        if (g_sem_cache[i].ptr == NULL) {
            slot = i;
            break;
        }
    }
    if (slot >= 0) {
        g_sem_cache[slot].semid = semid;
        g_sem_cache[slot].ptr = s;
    }
    pthread_mutex_unlock(&g_local_mtx);
    return s;
}

static void unmap_sem_set(int semid, struct ktr2_sem_set *s, int evict) {
    if (!s)
        return;
    pthread_mutex_lock(&g_local_mtx);
    for (int i = 0; i < KTR2_SEM_CACHE_SIZE; i++) {
        if (g_sem_cache[i].ptr == s && g_sem_cache[i].semid == semid) {
            if (evict) {
                g_sem_cache[i].semid = 0;
                g_sem_cache[i].ptr = NULL;
                pthread_mutex_unlock(&g_local_mtx);
                munmap(s, sizeof(*s));
                return;
            }
            pthread_mutex_unlock(&g_local_mtx);
            return;
        }
    }
    pthread_mutex_unlock(&g_local_mtx);
    munmap(s, sizeof(*s));
}

static void record_undo(int semid, unsigned short sem_num, short op) {
    pthread_mutex_lock(&g_local_mtx);
    for (int i = 0; i < KTR2_MAX_UNDO; i++) {
        if (g_undos[i].in_use && g_undos[i].semid == semid && g_undos[i].sem_num == sem_num) {
            g_undos[i].adj -= (int)op;
            pthread_mutex_unlock(&g_local_mtx);
            return;
        }
    }
    for (int i = 0; i < KTR2_MAX_UNDO; i++) {
        if (!g_undos[i].in_use) {
            g_undos[i].in_use = 1;
            g_undos[i].semid = semid;
            g_undos[i].sem_num = sem_num;
            g_undos[i].adj = -(int)op;
            break;
        }
    }
    pthread_mutex_unlock(&g_local_mtx);
}

static void apply_undos_on_exit(void) {
    struct ktr2_undo_entry local_undos[KTR2_MAX_UNDO];
    int count = 0;
    pthread_mutex_lock(&g_local_mtx);
    for (int i = 0; i < KTR2_MAX_UNDO; i++) {
        if (!g_undos[i].in_use || g_undos[i].adj == 0)
            continue;
        local_undos[count++] = g_undos[i];
        g_undos[i].in_use = 0;
        g_undos[i].adj = 0;
    }
    pthread_mutex_unlock(&g_local_mtx);
    for (int i = 0; i < count; i++) {
        int semid = local_undos[i].semid;
        unsigned short num = local_undos[i].sem_num;
        int adj = local_undos[i].adj;
        struct ktr2_sem_set *s = map_sem_set(semid);
        if (!s)
            continue;
        if (lock_sem_set(s) == 0) {
            if (!s->removed && num < (unsigned short)s->nsems) {
                int nv = s->vals[num] + adj;
                if (nv < 0)
                    nv = 0;
                s->vals[num] = nv;
                pthread_cond_broadcast(&s->cv);
            }
            pthread_mutex_unlock(&s->mtx);
        }
        unmap_sem_set(semid, s, 1);
    }
}

static void ensure_atexit(void) {
    pthread_mutex_lock(&g_local_mtx);
    if (!g_atexit_registered) {
        atexit(apply_undos_on_exit);
        g_atexit_registered = 1;
    }
    pthread_mutex_unlock(&g_local_mtx);
}

static int lookup_key_id(const char *kind, key_t key) {
    char kpath[128];
    snprintf(kpath, sizeof(kpath), "%s/%skey_%08x", KTR2_IPC_DIR, kind, (unsigned int)key);
    int fd = open(kpath, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    char buf[32];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = '\0';
    int id = atoi(buf);
    if (id <= 0)
        return -1;
    /* Verify target still exists */
    char tpath[128];
    snprintf(tpath, sizeof(tpath), "%s/%s_%d", KTR2_IPC_DIR, kind, id);
    if (access(tpath, F_OK) != 0) {
        unlink(kpath);
        return -1;
    }
    return id;
}

static int create_key_mapping(const char *kind, key_t key, int id) {
    char kpath[128];
    snprintf(kpath, sizeof(kpath), "%s/%skey_%08x", KTR2_IPC_DIR, kind, (unsigned int)key);
    mode_t old = umask(0);
    int fd = open(kpath, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    umask(old);
    if (fd < 0)
        return -1;
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%d\n", id);
    (void)write(fd, buf, (size_t)len);
    close(fd);
    return 0;
}

static void remove_key_mapping(const char *kind, key_t key) {
    if (key == IPC_PRIVATE)
        return;
    char kpath[128];
    snprintf(kpath, sizeof(kpath), "%s/%skey_%08x", KTR2_IPC_DIR, kind, (unsigned int)key);
    unlink(kpath);
}

/* ==================== System V Semaphores ==================== */

int semget(key_t key, int nsems, int semflg) {
    if (ensure_ipc_dir() < 0)
        return -1;
    ensure_atexit();

    if (key != IPC_PRIVATE) {
        int existing = lookup_key_id("sem", key);
        if (existing > 0) {
            if ((semflg & IPC_CREAT) && (semflg & IPC_EXCL)) {
                errno = EEXIST;
                return -1;
            }
            struct ktr2_sem_set *s = map_sem_set(existing);
            if (s) {
                int bad = (nsems > 0 && nsems > s->nsems);
                unmap_sem_set(existing, s, 0);
                if (bad) {
                    errno = EINVAL;
                    return -1;
                }
                return existing;
            }
        }
        if (!(semflg & IPC_CREAT)) {
            errno = ENOENT;
            return -1;
        }
    }

    if (nsems <= 0 || nsems > KTR2_MAX_SEMS) {
        errno = EINVAL;
        return -1;
    }

    int id = alloc_next_id("sem");
    if (id < 0)
        return -1;

    char path[128];
    snprintf(path, sizeof(path), "%s/sem_%d", KTR2_IPC_DIR, id);
    mode_t old = umask(0);
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    umask(old);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)sizeof(struct ktr2_sem_set)) < 0) {
        close(fd);
        unlink(path);
        return -1;
    }
    struct ktr2_sem_set *s = mmap(NULL, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (s == MAP_FAILED) {
        unlink(path);
        return -1;
    }

    memset(s, 0, sizeof(*s));
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_setrobust(&ma, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(&s->mtx, &ma);
    pthread_mutexattr_destroy(&ma);

    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setpshared(&ca, PTHREAD_PROCESS_SHARED);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&s->cv, &ca);
    pthread_condattr_destroy(&ca);

    s->key = key;
    s->id = id;
    s->nsems = nsems;
    s->mode = semflg & 0777;
    s->uid = geteuid();
    s->gid = getegid();
    s->ctime = time(NULL);
    s->version = 1;
    __sync_synchronize();
    s->magic = KTR2_SEM_MAGIC;
    munmap(s, sizeof(*s));

    if (key != IPC_PRIVATE) {
        if (create_key_mapping("sem", key, id) < 0) {
            unlink(path);
            if (errno == EEXIST) {
                if ((semflg & IPC_CREAT) && (semflg & IPC_EXCL)) {
                    errno = EEXIST;
                    return -1;
                }
                int existing = lookup_key_id("sem", key);
                if (existing > 0)
                    return existing;
            }
            return -1;
        }
    }
    return id;
}

int semtimedop(int semid, struct sembuf *sops, size_t nsops, const struct timespec *timeout) {
    if (!sops || nsops == 0) {
        errno = EINVAL;
        return -1;
    }
    struct ktr2_sem_set *s = map_sem_set(semid);
    if (!s)
        return -1;

    struct timespec abs_deadline = {0, 0};
    int has_timeout = 0;
    if (timeout) {
        if (timeout->tv_sec < 0 || timeout->tv_nsec < 0 || timeout->tv_nsec >= 1000000000L) {
            unmap_sem_set(semid, s, 0);
            errno = EINVAL;
            return -1;
        }
        clock_gettime(CLOCK_MONOTONIC, &abs_deadline);
        abs_deadline.tv_sec += timeout->tv_sec;
        abs_deadline.tv_nsec += timeout->tv_nsec;
        if (abs_deadline.tv_nsec >= 1000000000L) {
            abs_deadline.tv_sec += 1;
            abs_deadline.tv_nsec -= 1000000000L;
        }
        has_timeout = 1;
    }

    if (lock_sem_set(s) != 0) {
        unmap_sem_set(semid, s, 1);
        errno = EINVAL;
        return -1;
    }

    for (size_t i = 0; i < nsops; i++) {
        if (sops[i].sem_num >= (unsigned short)s->nsems) {
            pthread_mutex_unlock(&s->mtx);
            unmap_sem_set(semid, s, 0);
            errno = EFBIG;
            return -1;
        }
    }

    int ret = 0;
    for (;;) {
        if (s->removed) {
            errno = EIDRM;
            ret = -1;
            break;
        }
        int can_apply = 1;
        int nowait = 0;
        for (size_t i = 0; i < nsops; i++) {
            int val = s->vals[sops[i].sem_num];
            short op = sops[i].sem_op;
            if (op < 0 && val < -(int)op) {
                can_apply = 0;
                if (sops[i].sem_flg & IPC_NOWAIT)
                    nowait = 1;
                break;
            }
            if (op == 0 && val != 0) {
                can_apply = 0;
                if (sops[i].sem_flg & IPC_NOWAIT)
                    nowait = 1;
                break;
            }
        }
        if (can_apply) {
            pid_t me = getpid();
            int woke = 0;
            for (size_t i = 0; i < nsops; i++) {
                unsigned short num = sops[i].sem_num;
                short op = sops[i].sem_op;
                if (op != 0) {
                    s->vals[num] += (int)op;
                    s->pids[num] = me;
                    if (sops[i].sem_flg & SEM_UNDO)
                        record_undo(semid, num, op);
                    woke = 1;
                }
            }
            s->otime = time(NULL);
            if (woke)
                pthread_cond_broadcast(&s->cv);
            ret = 0;
            break;
        }
        if (nowait) {
            errno = EAGAIN;
            ret = -1;
            break;
        }
        int wrc;
        if (has_timeout) {
            wrc = pthread_cond_timedwait(&s->cv, &s->mtx, &abs_deadline);
            if (wrc == ETIMEDOUT) {
                errno = EAGAIN;
                ret = -1;
                break;
            }
        } else {
            wrc = pthread_cond_wait(&s->cv, &s->mtx);
        }
        if (wrc == EOWNERDEAD) {
            pthread_mutex_consistent(&s->mtx);
        } else if (wrc != 0 && wrc != EINTR) {
            errno = wrc;
            ret = -1;
            break;
        }
    }

    int evict = s->removed ? 1 : 0;
    pthread_mutex_unlock(&s->mtx);
    unmap_sem_set(semid, s, evict);
    return ret;
}

int semop(int semid, struct sembuf *sops, size_t nsops) {
    return semtimedop(semid, sops, nsops, NULL);
}

int semctl(int semid, int semnum, int cmd, ...) {
    union ktr2_semun arg;
    memset(&arg, 0, sizeof(arg));
    if (cmd == SETVAL || cmd == GETALL || cmd == SETALL || cmd == IPC_STAT || cmd == IPC_SET || cmd == IPC_INFO || cmd == SEM_INFO) {
        va_list ap;
        va_start(ap, cmd);
        arg = va_arg(ap, union ktr2_semun);
        va_end(ap);
    }

    struct ktr2_sem_set *s = map_sem_set(semid);
    if (!s)
        return -1;
    if (lock_sem_set(s) != 0) {
        unmap_sem_set(semid, s, 1);
        errno = EINVAL;
        return -1;
    }

    int ret = 0;
    int unlink_after = 0;
    key_t rm_key = IPC_PRIVATE;

    switch (cmd) {
    case GETVAL:
        if (semnum < 0 || semnum >= s->nsems) { errno = EINVAL; ret = -1; }
        else ret = s->vals[semnum];
        break;
    case SETVAL:
        if (semnum < 0 || semnum >= s->nsems || arg.val < 0) { errno = EINVAL; ret = -1; }
        else {
            s->vals[semnum] = arg.val;
            s->pids[semnum] = getpid();
            s->ctime = time(NULL);
            pthread_cond_broadcast(&s->cv);
            ret = 0;
        }
        break;
    case GETALL:
        if (!arg.array) { errno = EFAULT; ret = -1; }
        else {
            for (int i = 0; i < s->nsems; i++)
                arg.array[i] = (unsigned short)s->vals[i];
            ret = 0;
        }
        break;
    case SETALL:
        if (!arg.array) { errno = EFAULT; ret = -1; }
        else {
            for (int i = 0; i < s->nsems; i++)
                s->vals[i] = (int)arg.array[i];
            s->ctime = time(NULL);
            pthread_cond_broadcast(&s->cv);
            ret = 0;
        }
        break;
    case GETPID:
        if (semnum < 0 || semnum >= s->nsems) { errno = EINVAL; ret = -1; }
        else ret = (int)s->pids[semnum];
        break;
    case GETNCNT:
        if (semnum < 0 || semnum >= s->nsems) { errno = EINVAL; ret = -1; }
        else ret = s->ncnt[semnum];
        break;
    case GETZCNT:
        if (semnum < 0 || semnum >= s->nsems) { errno = EINVAL; ret = -1; }
        else ret = s->zcnt[semnum];
        break;
    case IPC_STAT:
        if (!arg.buf) { errno = EFAULT; ret = -1; }
        else {
            memset(arg.buf, 0, sizeof(*arg.buf));
            arg.buf->sem_perm.__key = s->key;
            arg.buf->sem_perm.uid = s->uid;
            arg.buf->sem_perm.gid = s->gid;
            arg.buf->sem_perm.cuid = s->uid;
            arg.buf->sem_perm.cgid = s->gid;
            arg.buf->sem_perm.mode = (unsigned short)s->mode;
            arg.buf->sem_nsems = (unsigned long)s->nsems;
            arg.buf->sem_otime = s->otime;
            arg.buf->sem_ctime = s->ctime;
            ret = 0;
        }
        break;
    case IPC_SET:
        if (!arg.buf) { errno = EFAULT; ret = -1; }
        else {
            s->mode = arg.buf->sem_perm.mode & 0777;
            s->ctime = time(NULL);
            ret = 0;
        }
        break;
    case IPC_RMID:
        s->removed = 1;
        rm_key = s->key;
        unlink_after = 1;
        pthread_cond_broadcast(&s->cv);
        ret = 0;
        break;
    default:
        errno = EINVAL;
        ret = -1;
        break;
    }

    pthread_mutex_unlock(&s->mtx);
    unmap_sem_set(semid, s, unlink_after);

    if (unlink_after) {
        char path[128];
        snprintf(path, sizeof(path), "%s/sem_%d", KTR2_IPC_DIR, semid);
        unlink(path);
        remove_key_mapping("sem", rm_key);
    }
    return ret;
}

/* ==================== System V Shared Memory ==================== */

static int read_shm_meta(int shmid, struct ktr2_shm_meta *meta) {
    char mpath[128];
    snprintf(mpath, sizeof(mpath), "%s/shmm_%d", KTR2_IPC_DIR, shmid);
    int fd = open(mpath, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, meta, sizeof(*meta));
    close(fd);
    if (n != (ssize_t)sizeof(*meta) || meta->magic != KTR2_SHM_MAGIC)
        return -1;
    return 0;
}

static int write_shm_meta(int shmid, const struct ktr2_shm_meta *meta) {
    char mpath[128];
    snprintf(mpath, sizeof(mpath), "%s/shmm_%d", KTR2_IPC_DIR, shmid);
    mode_t old = umask(0);
    int fd = open(mpath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    umask(old);
    if (fd < 0)
        return -1;
    ssize_t n = write(fd, meta, sizeof(*meta));
    close(fd);
    return (n == (ssize_t)sizeof(*meta)) ? 0 : -1;
}

int shmget(key_t key, size_t size, int shmflg) {
    if (ensure_ipc_dir() < 0)
        return -1;

    if (key != IPC_PRIVATE) {
        int existing = lookup_key_id("shm", key);
        if (existing > 0) {
            if ((shmflg & IPC_CREAT) && (shmflg & IPC_EXCL)) {
                errno = EEXIST;
                return -1;
            }
            struct ktr2_shm_meta meta;
            if (read_shm_meta(existing, &meta) == 0) {
                if (size > 0 && size > meta.size) {
                    errno = EINVAL;
                    return -1;
                }
                return existing;
            }
        }
        if (!(shmflg & IPC_CREAT)) {
            errno = ENOENT;
            return -1;
        }
    }

    if (size == 0) {
        errno = EINVAL;
        return -1;
    }

    long pagesz = sysconf(_SC_PAGESIZE);
    if (pagesz <= 0)
        pagesz = 4096;
    size_t alloc_size = (size + (size_t)pagesz - 1) & ~((size_t)pagesz - 1);

    int id = alloc_next_id("shm");
    if (id < 0)
        return -1;

    char dpath[128];
    snprintf(dpath, sizeof(dpath), "%s/shm_%d", KTR2_IPC_DIR, id);
    mode_t old = umask(0);
    int fd = open(dpath, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    umask(old);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)alloc_size) < 0) {
        close(fd);
        unlink(dpath);
        return -1;
    }
    close(fd);

    struct ktr2_shm_meta meta;
    memset(&meta, 0, sizeof(meta));
    meta.magic = KTR2_SHM_MAGIC;
    meta.key = key;
    meta.id = id;
    meta.size = size;
    meta.mode = shmflg & 0777;
    meta.uid = geteuid();
    meta.gid = getegid();
    meta.cpid = getpid();
    meta.ctime = time(NULL);
    if (write_shm_meta(id, &meta) < 0) {
        unlink(dpath);
        return -1;
    }

    if (key != IPC_PRIVATE) {
        if (create_key_mapping("shm", key, id) < 0) {
            unlink(dpath);
            char mpath[128];
            snprintf(mpath, sizeof(mpath), "%s/shmm_%d", KTR2_IPC_DIR, id);
            unlink(mpath);
            if (errno == EEXIST) {
                if ((shmflg & IPC_CREAT) && (shmflg & IPC_EXCL)) {
                    errno = EEXIST;
                    return -1;
                }
                int existing = lookup_key_id("shm", key);
                if (existing > 0)
                    return existing;
            }
            return -1;
        }
    }
    return id;
}

void *shmat(int shmid, const void *shmaddr, int shmflg) {
    struct ktr2_shm_meta meta;
    if (read_shm_meta(shmid, &meta) < 0) {
        errno = EINVAL;
        return (void *)-1;
    }

    char dpath[128];
    snprintf(dpath, sizeof(dpath), "%s/shm_%d", KTR2_IPC_DIR, shmid);
    int open_flags = (shmflg & SHM_RDONLY) ? O_RDONLY : O_RDWR;
    int fd = open(dpath, open_flags | O_CLOEXEC);
    if (fd < 0) {
        errno = EINVAL;
        return (void *)-1;
    }
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size <= 0) {
        close(fd);
        errno = EINVAL;
        return (void *)-1;
    }
    size_t map_len = (size_t)st.st_size;
    int prot = PROT_READ | ((shmflg & SHM_RDONLY) ? 0 : PROT_WRITE);
    int mflags = MAP_SHARED | (shmaddr ? MAP_FIXED : 0);
    void *addr = mmap((void *)shmaddr, map_len, prot, mflags, fd, 0);
    close(fd);
    if (addr == MAP_FAILED) {
        return (void *)-1;
    }

    pthread_mutex_lock(&g_local_mtx);
    for (int i = 0; i < KTR2_MAX_ATTACH; i++) {
        if (!g_attaches[i].in_use) {
            g_attaches[i].in_use = 1;
            g_attaches[i].addr = addr;
            g_attaches[i].size = map_len;
            g_attaches[i].shmid = shmid;
            break;
        }
    }
    pthread_mutex_unlock(&g_local_mtx);

    meta.lpid = getpid();
    meta.atime = time(NULL);
    meta.nattch++;
    (void)write_shm_meta(shmid, &meta);
    return addr;
}

int shmdt(const void *shmaddr) {
    size_t len = 0;
    int shmid = -1;
    pthread_mutex_lock(&g_local_mtx);
    for (int i = 0; i < KTR2_MAX_ATTACH; i++) {
        if (g_attaches[i].in_use && g_attaches[i].addr == shmaddr) {
            len = g_attaches[i].size;
            shmid = g_attaches[i].shmid;
            g_attaches[i].in_use = 0;
            g_attaches[i].addr = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_local_mtx);

    if (shmid < 0) {
        errno = EINVAL;
        return -1;
    }
    int rc = munmap((void *)shmaddr, len);
    struct ktr2_shm_meta meta;
    if (read_shm_meta(shmid, &meta) == 0) {
        meta.lpid = getpid();
        meta.dtime = time(NULL);
        if (meta.nattch > 0)
            meta.nattch--;
        if (meta.removed && meta.nattch == 0) {
            char dpath[128], mpath[128];
            snprintf(dpath, sizeof(dpath), "%s/shm_%d", KTR2_IPC_DIR, shmid);
            snprintf(mpath, sizeof(mpath), "%s/shmm_%d", KTR2_IPC_DIR, shmid);
            unlink(dpath);
            unlink(mpath);
        } else {
            (void)write_shm_meta(shmid, &meta);
        }
    }
    return rc;
}

int shmctl(int shmid, int cmd, struct shmid_ds *buf) {
    struct ktr2_shm_meta meta;
    if (read_shm_meta(shmid, &meta) < 0) {
        errno = EINVAL;
        return -1;
    }
    switch (cmd) {
    case IPC_STAT:
        if (!buf) { errno = EFAULT; return -1; }
        memset(buf, 0, sizeof(*buf));
        buf->shm_perm.__key = meta.key;
        buf->shm_perm.uid = meta.uid;
        buf->shm_perm.gid = meta.gid;
        buf->shm_perm.cuid = meta.uid;
        buf->shm_perm.cgid = meta.gid;
        buf->shm_perm.mode = (unsigned short)meta.mode;
        buf->shm_segsz = meta.size;
        buf->shm_cpid = meta.cpid;
        buf->shm_lpid = meta.lpid;
        buf->shm_nattch = (shmatt_t)meta.nattch;
        buf->shm_atime = meta.atime;
        buf->shm_dtime = meta.dtime;
        buf->shm_ctime = meta.ctime;
        return 0;
    case IPC_SET:
        if (!buf) { errno = EFAULT; return -1; }
        meta.mode = buf->shm_perm.mode & 0777;
        meta.ctime = time(NULL);
        return write_shm_meta(shmid, &meta);
    case IPC_RMID: {
        remove_key_mapping("shm", meta.key);
        meta.removed = 1;
        meta.ctime = time(NULL);
        if (meta.nattch <= 0) {
            char dpath[128], mpath[128];
            snprintf(dpath, sizeof(dpath), "%s/shm_%d", KTR2_IPC_DIR, shmid);
            snprintf(mpath, sizeof(mpath), "%s/shmm_%d", KTR2_IPC_DIR, shmid);
            unlink(dpath);
            unlink(mpath);
        } else {
            (void)write_shm_meta(shmid, &meta);
        }
        return 0;
    }
    default:
        errno = EINVAL;
        return -1;
    }
}

/* ==================== System V Message Queues (for gamescope --mangoapp) ==================== */

#define KTR2_MSG_MAGIC 0x4B544D51u /* "KTMQ" */
#define KTR2_MSG_SLOTS 64
#define KTR2_MSG_MAX_BODY 1024
#define KTR2_MSG_CACHE_SIZE 32

struct ktr2_msg_slot {
    int used;
    long mtype;
    size_t msize;
    uint64_t seq;
    uint8_t data[KTR2_MSG_MAX_BODY];
};

struct ktr2_msg_queue {
    uint32_t magic;
    uint32_t version;
    pthread_mutex_t mtx;
    pthread_cond_t cv_not_empty;
    pthread_cond_t cv_not_full;
    key_t key;
    int id;
    int mode;
    uid_t uid;
    gid_t gid;
    int removed;
    size_t count;
    size_t cbytes;
    uint64_t next_seq;
    pid_t lspid;
    pid_t lrpid;
    time_t stime;
    time_t rtime;
    time_t ctime;
    struct ktr2_msg_slot slots[KTR2_MSG_SLOTS];
};

struct ktr2_msg_cache_entry {
    int msqid;
    struct ktr2_msg_queue *ptr;
};
static struct ktr2_msg_cache_entry g_msg_cache[KTR2_MSG_CACHE_SIZE];

static int lock_msg_queue(struct ktr2_msg_queue *q) {
    int rc = pthread_mutex_lock(&q->mtx);
    if (rc == EOWNERDEAD) {
        pthread_mutex_consistent(&q->mtx);
        return 0;
    }
    return rc;
}

static struct ktr2_msg_queue *map_msg_queue(int msqid) {
    if (msqid <= 0) {
        errno = EINVAL;
        return NULL;
    }
    pthread_mutex_lock(&g_local_mtx);
    for (int i = 0; i < KTR2_MSG_CACHE_SIZE; i++) {
        if (g_msg_cache[i].msqid == msqid && g_msg_cache[i].ptr != NULL) {
            struct ktr2_msg_queue *cached = g_msg_cache[i].ptr;
            if (!cached->removed && cached->magic == KTR2_MSG_MAGIC) {
                pthread_mutex_unlock(&g_local_mtx);
                return cached;
            }
            munmap(cached, sizeof(*cached));
            g_msg_cache[i].msqid = 0;
            g_msg_cache[i].ptr = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_local_mtx);

    char path[128];
    snprintf(path, sizeof(path), "%s/msg_%d", KTR2_IPC_DIR, msqid);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        errno = EINVAL;
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) < 0 || (size_t)st.st_size < sizeof(struct ktr2_msg_queue)) {
        close(fd);
        errno = EINVAL;
        return NULL;
    }
    struct ktr2_msg_queue *q = mmap(NULL, sizeof(*q), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (q == MAP_FAILED) {
        errno = EINVAL;
        return NULL;
    }
    if (q->magic != KTR2_MSG_MAGIC) {
        munmap(q, sizeof(*q));
        errno = EINVAL;
        return NULL;
    }
    pthread_mutex_lock(&g_local_mtx);
    for (int i = 0; i < KTR2_MSG_CACHE_SIZE; i++) {
        if (g_msg_cache[i].ptr == NULL) {
            g_msg_cache[i].msqid = msqid;
            g_msg_cache[i].ptr = q;
            break;
        }
    }
    pthread_mutex_unlock(&g_local_mtx);
    return q;
}

static void unmap_msg_queue(int msqid, struct ktr2_msg_queue *q, int evict) {
    if (!q) return;
    pthread_mutex_lock(&g_local_mtx);
    for (int i = 0; i < KTR2_MSG_CACHE_SIZE; i++) {
        if (g_msg_cache[i].ptr == q && g_msg_cache[i].msqid == msqid) {
            if (evict) {
                g_msg_cache[i].msqid = 0;
                g_msg_cache[i].ptr = NULL;
                pthread_mutex_unlock(&g_local_mtx);
                munmap(q, sizeof(*q));
                return;
            }
            pthread_mutex_unlock(&g_local_mtx);
            return;
        }
    }
    pthread_mutex_unlock(&g_local_mtx);
    munmap(q, sizeof(*q));
}

int msgget(key_t key, int msgflg) {
    if (ensure_ipc_dir() < 0)
        return -1;

    if (key != IPC_PRIVATE) {
        int existing = lookup_key_id("msg", key);
        if (existing > 0) {
            struct ktr2_msg_queue *q = map_msg_queue(existing);
            if (q && !q->removed) {
                if ((msgflg & IPC_CREAT) && (msgflg & IPC_EXCL)) {
                    unmap_msg_queue(existing, q, 0);
                    errno = EEXIST;
                    return -1;
                }
                unmap_msg_queue(existing, q, 0);
                return existing;
            }
            if (q) unmap_msg_queue(existing, q, 1);
            remove_key_mapping("msg", key);
        }
        if (!(msgflg & IPC_CREAT)) {
            errno = ENOENT;
            return -1;
        }
    }

    int id = alloc_next_id("msg");
    if (id < 0)
        return -1;

    char path[128];
    snprintf(path, sizeof(path), "%s/msg_%d", KTR2_IPC_DIR, id);
    mode_t old = umask(0);
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    umask(old);
    if (fd < 0)
        return -1;
    if (ftruncate(fd, (off_t)sizeof(struct ktr2_msg_queue)) < 0) {
        close(fd);
        unlink(path);
        return -1;
    }
    struct ktr2_msg_queue *q = mmap(NULL, sizeof(*q), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (q == MAP_FAILED) {
        unlink(path);
        return -1;
    }
    memset(q, 0, sizeof(*q));

    pthread_mutexattr_t mattr;
    pthread_mutexattr_init(&mattr);
    pthread_mutexattr_setpshared(&mattr, PTHREAD_PROCESS_SHARED);
    pthread_mutexattr_setrobust(&mattr, PTHREAD_MUTEX_ROBUST);
    pthread_mutex_init(&q->mtx, &mattr);
    pthread_mutexattr_destroy(&mattr);

    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    pthread_condattr_setpshared(&cattr, PTHREAD_PROCESS_SHARED);
    pthread_cond_init(&q->cv_not_empty, &cattr);
    pthread_cond_init(&q->cv_not_full, &cattr);
    pthread_condattr_destroy(&cattr);

    q->key = key;
    q->id = id;
    q->mode = msgflg & 0777;
    q->uid = geteuid();
    q->gid = getegid();
    q->ctime = time(NULL);
    q->version = 1;
    __sync_synchronize();
    q->magic = KTR2_MSG_MAGIC;
    munmap(q, sizeof(*q));

    if (key != IPC_PRIVATE) {
        if (create_key_mapping("msg", key, id) < 0) {
            unlink(path);
            if (errno == EEXIST) {
                if ((msgflg & IPC_CREAT) && (msgflg & IPC_EXCL)) {
                    errno = EEXIST;
                    return -1;
                }
                int existing = lookup_key_id("msg", key);
                if (existing > 0)
                    return existing;
            }
            return -1;
        }
    }
    return id;
}

int msgsnd(int msqid, const void *msgp, size_t msgsz, int msgflg) {
    if (!msgp) { errno = EFAULT; return -1; }
    if (msgsz > KTR2_MSG_MAX_BODY) { errno = EINVAL; return -1; }
    long mtype = 0;
    memcpy(&mtype, msgp, sizeof(long));
    if (mtype <= 0) { errno = EINVAL; return -1; }

    struct ktr2_msg_queue *q = map_msg_queue(msqid);
    if (!q) return -1;

    if (lock_msg_queue(q) != 0) {
        unmap_msg_queue(msqid, q, 0);
        errno = EINVAL;
        return -1;
    }

    int slot = -1;
    for (;;) {
        if (q->removed) {
            pthread_mutex_unlock(&q->mtx);
            unmap_msg_queue(msqid, q, 1);
            errno = EIDRM;
            return -1;
        }
        for (int i = 0; i < KTR2_MSG_SLOTS; i++) {
            if (!q->slots[i].used) {
                slot = i;
                break;
            }
        }
        if (slot >= 0) break;
        if (msgflg & IPC_NOWAIT) {
            pthread_mutex_unlock(&q->mtx);
            unmap_msg_queue(msqid, q, 0);
            errno = EAGAIN;
            return -1;
        }
        pthread_cond_wait(&q->cv_not_full, &q->mtx);
    }

    q->slots[slot].used = 1;
    q->slots[slot].mtype = mtype;
    q->slots[slot].msize = msgsz;
    q->slots[slot].seq = ++q->next_seq;
    if (msgsz > 0)
        memcpy(q->slots[slot].data, (const uint8_t *)msgp + sizeof(long), msgsz);
    q->count++;
    q->cbytes += msgsz;
    q->lspid = getpid();
    q->stime = time(NULL);

    pthread_cond_broadcast(&q->cv_not_empty);
    pthread_mutex_unlock(&q->mtx);
    unmap_msg_queue(msqid, q, 0);
    return 0;
}

ssize_t msgrcv(int msqid, void *msgp, size_t msgsz, long msgtyp, int msgflg) {
    if (!msgp) { errno = EFAULT; return -1; }
    struct ktr2_msg_queue *q = map_msg_queue(msqid);
    if (!q) return -1;

    if (lock_msg_queue(q) != 0) {
        unmap_msg_queue(msqid, q, 0);
        errno = EINVAL;
        return -1;
    }

    int best = -1;
    for (;;) {
        if (q->removed) {
            pthread_mutex_unlock(&q->mtx);
            unmap_msg_queue(msqid, q, 1);
            errno = EIDRM;
            return -1;
        }
        best = -1;
        for (int i = 0; i < KTR2_MSG_SLOTS; i++) {
            if (!q->slots[i].used) continue;
            long mt = q->slots[i].mtype;
            int match = 0;
            if (msgtyp == 0) {
                match = 1;
            } else if (msgtyp > 0) {
#ifdef MSG_EXCEPT
                match = (msgflg & MSG_EXCEPT) ? (mt != msgtyp) : (mt == msgtyp);
#else
                match = (mt == msgtyp);
#endif
            } else {
                match = (mt <= -msgtyp);
            }
            if (!match) continue;
            if (best < 0) {
                best = i;
            } else if (msgtyp < 0) {
                if (mt < q->slots[best].mtype ||
                    (mt == q->slots[best].mtype && q->slots[i].seq < q->slots[best].seq))
                    best = i;
            } else if (q->slots[i].seq < q->slots[best].seq) {
                best = i;
            }
        }
        if (best >= 0) break;
        if (msgflg & IPC_NOWAIT) {
            pthread_mutex_unlock(&q->mtx);
            unmap_msg_queue(msqid, q, 0);
            errno = ENOMSG;
            return -1;
        }
        pthread_cond_wait(&q->cv_not_empty, &q->mtx);
    }

    size_t sz = q->slots[best].msize;
    if (sz > msgsz && !(msgflg & MSG_NOERROR)) {
        pthread_mutex_unlock(&q->mtx);
        unmap_msg_queue(msqid, q, 0);
        errno = E2BIG;
        return -1;
    }
    size_t copy_len = sz > msgsz ? msgsz : sz;
    long out_type = q->slots[best].mtype;
    memcpy(msgp, &out_type, sizeof(long));
    if (copy_len > 0)
        memcpy((uint8_t *)msgp + sizeof(long), q->slots[best].data, copy_len);

    q->slots[best].used = 0;
    if (q->count > 0) q->count--;
    if (q->cbytes >= sz) q->cbytes -= sz;
    q->lrpid = getpid();
    q->rtime = time(NULL);

    pthread_cond_broadcast(&q->cv_not_full);
    pthread_mutex_unlock(&q->mtx);
    unmap_msg_queue(msqid, q, 0);
    return (ssize_t)copy_len;
}

int msgctl(int msqid, int cmd, struct msqid_ds *buf) {
    struct ktr2_msg_queue *q = map_msg_queue(msqid);
    if (!q) return -1;
    if (lock_msg_queue(q) != 0) {
        unmap_msg_queue(msqid, q, 0);
        errno = EINVAL;
        return -1;
    }
    switch (cmd) {
    case IPC_STAT:
        if (!buf) { pthread_mutex_unlock(&q->mtx); unmap_msg_queue(msqid, q, 0); errno = EFAULT; return -1; }
        memset(buf, 0, sizeof(*buf));
        buf->msg_perm.__key = q->key;
        buf->msg_perm.uid = q->uid;
        buf->msg_perm.gid = q->gid;
        buf->msg_perm.cuid = q->uid;
        buf->msg_perm.cgid = q->gid;
        buf->msg_perm.mode = (unsigned short)q->mode;
        buf->msg_stime = q->stime;
        buf->msg_rtime = q->rtime;
        buf->msg_ctime = q->ctime;
        buf->__msg_cbytes = q->cbytes;
        buf->msg_qnum = q->count;
        buf->msg_qbytes = KTR2_MSG_SLOTS * KTR2_MSG_MAX_BODY;
        buf->msg_lspid = q->lspid;
        buf->msg_lrpid = q->lrpid;
        pthread_mutex_unlock(&q->mtx);
        unmap_msg_queue(msqid, q, 0);
        return 0;
    case IPC_SET:
        if (!buf) { pthread_mutex_unlock(&q->mtx); unmap_msg_queue(msqid, q, 0); errno = EFAULT; return -1; }
        q->mode = buf->msg_perm.mode & 0777;
        q->ctime = time(NULL);
        pthread_mutex_unlock(&q->mtx);
        unmap_msg_queue(msqid, q, 0);
        return 0;
    case IPC_RMID: {
        key_t key = q->key;
        q->removed = 1;
        pthread_cond_broadcast(&q->cv_not_empty);
        pthread_cond_broadcast(&q->cv_not_full);
        pthread_mutex_unlock(&q->mtx);
        remove_key_mapping("msg", key);
        char path[128];
        snprintf(path, sizeof(path), "%s/msg_%d", KTR2_IPC_DIR, msqid);
        unlink(path);
        unmap_msg_queue(msqid, q, 1);
        return 0;
    }
    default:
        pthread_mutex_unlock(&q->mtx);
        unmap_msg_queue(msqid, q, 0);
        errno = EINVAL;
        return -1;
    }
}

/*
 * Steam ARM64's steamwebhelper.sh hardcodes `export LIBGL_KOPPER_DISABLE=true`
 * (forcing Mesa software llvmpipe fallback on Xwayland without glamor) and
 * `taskset 0x7c` (which pins onto slow A55 cores 2-3 and drops big core 7).
 * Override both cleanly at process startup without mutating Steam's verified
 * files on disk.
 */
__attribute__((constructor))
static void ktr2_runtime_perf_init(void) {
    char comm[32] = {0};
    int fd = open("/proc/self/comm", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = read(fd, comm, sizeof(comm) - 1);
        close(fd);
        if (n > 0) {
            while (n > 0 && (comm[n - 1] == '\n' || comm[n - 1] == '\r'))
                comm[--n] = '\0';
        }
    }
    /*
     * steamwebhelper hosts SP, MainMenu (S4), QuickAccess (S3), and
     * NotificationToasts as child X11 subwindows inside one top-level window.
     * Gamescope WSI (XWayland bypass) attaches a single wl_surface swapchain
     * per top-level X11 window, causing create_swapchain collisions, GPU
     * process crashes (exit_code=8704), and dimmed screens with invisible
     * S3/S4 menus. Disabling Gamescope WSI only for steamwebhelper lets
     * ANGLE/PanVK present each subwindow through PanVK's X11 WSI so Xwayland
     * composites menus cleanly while games keep ENABLE_GAMESCOPE_WSI=1.
     */
    if (strcmp(comm, "steamwebhelper") == 0) {
        setenv("ENABLE_GAMESCOPE_WSI", "0", 1);
        setenv("DISABLE_GAMESCOPE_WSI", "1", 1);
    }
    const char *big_cores = getenv("KTR2_BIG_CORES");
    if (big_cores && strcmp(big_cores, "1") == 0) {
        if (strcmp(comm, "steamwebhelper") == 0 ||
            strcmp(comm, "gamescope") == 0 ||
            strcmp(comm, "gamescope-wl") == 0 ||
            strcmp(comm, "weston") == 0) {
            cpu_set_t set;
            CPU_ZERO(&set);
            for (int cpu = 4; cpu <= 7; cpu++)
                CPU_SET(cpu, &set);
            (void)sched_setaffinity(0, sizeof(set), &set);
        }
    }
}

static int is_steamwebhelper_path(const char *path) {
    if (!path)
        return 0;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    return strcmp(base, "steamwebhelper") == 0;
}

extern char **environ;

static char **maybe_append_angle_vk(const char *pathname, char *const argv[]) {
    if (!is_steamwebhelper_path(pathname) || !argv)
        return NULL;
    const char *angle_vk = getenv("KTR2_ANGLE_VULKAN");
    const char *ui_scale = getenv("KTR2_UI_SCALE");
    const char *extra_args = getenv("KTR2_CHROME_EXTRA_ARGS");
    int want_angle = (angle_vk && strcmp(angle_vk, "1") == 0);
    int want_scale = (ui_scale && ui_scale[0] != '\0');
    int want_extra = (extra_args && extra_args[0] != '\0');
    if (!want_angle && !want_scale && !want_extra)
        return NULL;
    int argc = 0;
    int has_angle = 0;
    int has_scale = 0;
    int enable_feat_idx = -1;
    while (argv[argc]) {
        if (strncmp(argv[argc], "--use-angle=", 12) == 0)
            has_angle = 1;
        if (strncmp(argv[argc], "--force-device-scale-factor=", 28) == 0)
            has_scale = 1;
        if (strncmp(argv[argc], "--enable-features=", 18) == 0)
            enable_feat_idx = argc;
        argc++;
    }
    if (has_angle) want_angle = 0;
    if (has_scale) want_scale = 0;
    /* Only inject extra args into the top-level steamwebhelper (not zygote/gpu/renderer children that already inherit or have --type=). */
    int is_child = 0;
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--type=", 7) == 0) {
            is_child = 1;
            break;
        }
    }
    if (is_child) want_extra = 0;
    if ((!want_angle && !want_scale && !want_extra) || argc >= 480)
        return NULL;
    char **new_argv = (char **)malloc((size_t)(argc + 32) * sizeof(char *));
    if (!new_argv)
        return NULL;
    for (int i = 0; i < argc; i++)
        new_argv[i] = argv[i];
    int out = argc;
    if (want_angle) {
        new_argv[out++] = (char *)"--use-gl=angle";
        new_argv[out++] = (char *)"--use-angle=vulkan";
        /* Merge Vulkan + shared ANGLE/Skia Vulkan (+ optional KTR2_CHROME_EXTRA_FEATURES) into existing --enable-features=... */
        const char *extra_feats = getenv("KTR2_CHROME_EXTRA_FEATURES");
        char vk_feats[512];
        if (extra_feats && extra_feats[0] != '\0')
            snprintf(vk_feats, sizeof(vk_feats), ",Vulkan,DefaultANGLEVulkan,VulkanFromANGLE,%s", extra_feats);
        else
            snprintf(vk_feats, sizeof(vk_feats), ",Vulkan,DefaultANGLEVulkan,VulkanFromANGLE");
        if (enable_feat_idx >= 0 && !strstr(argv[enable_feat_idx], "Vulkan")) {
            size_t flen = strlen(argv[enable_feat_idx]);
            size_t vlen = strlen(vk_feats);
            char *merged = (char *)malloc(flen + vlen + 1);
            if (merged) {
                snprintf(merged, flen + vlen + 1, "%s%s", argv[enable_feat_idx], vk_feats);
                new_argv[enable_feat_idx] = merged;
            }
        } else if (enable_feat_idx < 0) {
            size_t vlen = strlen(vk_feats);
            char *flag = (char *)malloc(19 + vlen);
            if (flag) {
                snprintf(flag, 19 + vlen, "--enable-features=%s", vk_feats + 1);
                new_argv[out++] = flag;
            }
        }
    }
    if (want_extra) {
        char *dup = strdup(extra_args);
        if (dup) {
            char *p = dup;
            while (*p && out < argc + 28) {
                while (*p == ' ' || *p == '\t') p++;
                if (!*p) break;
                char *start = p;
                while (*p && *p != ' ' && *p != '\t') p++;
                if (*p) *p++ = '\0';
                new_argv[out++] = start;
            }
        }
    }
    if (want_scale) {
        size_t slen = strlen(ui_scale);
        char *flag = (char *)malloc(29 + slen);
        if (flag) {
            snprintf(flag, 29 + slen, "--force-device-scale-factor=%s", ui_scale);
            new_argv[out++] = flag;
        }
    }
    new_argv[out] = NULL;
    return new_argv;
}

static int env_has_prefix(const char *entry, const char *key_eq) {
    return strncmp(entry, key_eq, strlen(key_eq)) == 0;
}

/*
 * Build a sanitized envp for steamwebhelper execve when KTR2_ALLOW_ZINK_KOPPER=1:
 *  - Top-level browser process (no --type=): strip LIBGL_KOPPER_DISABLE and enable
 *    Zink hardware GLX for Valve's GL Composer Thread without calling unsafe unsetenv().
 *  - Child processes (--type=gpu-process/zygote/renderer/utility): strip Zink overrides
 *    so Chromium's GPU process stays on pure ANGLE Vulkan without driver conflict.
 */
static char **maybe_filter_steamwebhelper_env(const char *pathname, char *const argv[], char *const envp[]) {
    if (!is_steamwebhelper_path(pathname) || !argv || !envp)
        return NULL;
    const char *allow_kopper = getenv("KTR2_ALLOW_ZINK_KOPPER");
    if (!allow_kopper || strcmp(allow_kopper, "1") != 0)
        return NULL;

    int is_child = 0;
    for (int i = 1; argv[i]; i++) {
        if (strncmp(argv[i], "--type=", 7) == 0) {
            is_child = 1;
            break;
        }
    }

    int envc = 0;
    while (envp[envc]) envc++;
    char **new_envp = (char **)malloc((size_t)(envc + 12) * sizeof(char *));
    if (!new_envp)
        return NULL;

    int out = 0;
    for (int i = 0; i < envc; i++) {
        const char *e = envp[i];
        if (env_has_prefix(e, "LIBGL_KOPPER_DISABLE=") ||
            env_has_prefix(e, "MESA_LOADER_DRIVER_OVERRIDE=") ||
            env_has_prefix(e, "GALLIUM_DRIVER=") ||
            env_has_prefix(e, "LIBGL_KOPPER_DRI2=") ||
            env_has_prefix(e, "ENABLE_GAMESCOPE_WSI=") ||
            env_has_prefix(e, "DISABLE_GAMESCOPE_WSI=")) {
            continue;
        }
        new_envp[out++] = envp[i];
    }

    new_envp[out++] = (char *)"ENABLE_GAMESCOPE_WSI=0";
    new_envp[out++] = (char *)"DISABLE_GAMESCOPE_WSI=1";
    if (!is_child) {
        new_envp[out++] = (char *)"MESA_LOADER_DRIVER_OVERRIDE=zink";
        new_envp[out++] = (char *)"GALLIUM_DRIVER=zink";
        const char *dri2 = getenv("KTR2_ZINK_DRI2");
        if (dri2 && strcmp(dri2, "1") == 0)
            new_envp[out++] = (char *)"LIBGL_KOPPER_DRI2=1";
    }
    new_envp[out] = NULL;
    return new_envp;
}

int execve(const char *pathname, char *const argv[], char *const envp[]) {
    typedef int (*execve_fn)(const char *, char *const[], char *const[]);
    execve_fn real_execve = (execve_fn)dlsym(RTLD_NEXT, "execve");
    if (!real_execve) { errno = ENOSYS; return -1; }
    char **new_argv = maybe_append_angle_vk(pathname, argv);
    char **new_envp = maybe_filter_steamwebhelper_env(pathname, argv, envp);
    if (new_argv || new_envp) {
        int rc = real_execve(pathname, new_argv ? new_argv : argv, new_envp ? new_envp : envp);
        int saved = errno;
        free(new_argv);
        free(new_envp);
        errno = saved;
        return rc;
    }
    return real_execve(pathname, argv, envp);
}

int execv(const char *pathname, char *const argv[]) {
    return execve(pathname, argv, environ);
}

int execvp(const char *file, char *const argv[]) {
    if (file && strchr(file, '/'))
        return execve(file, argv, environ);
    typedef int (*execvp_fn)(const char *, char *const[]);
    execvp_fn real_execvp = (execvp_fn)dlsym(RTLD_NEXT, "execvp");
    if (!real_execvp) { errno = ENOSYS; return -1; }
    return real_execvp(file, argv);
}

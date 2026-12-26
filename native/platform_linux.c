/* Read-only Linux platform helpers for sweepwt. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/resource.h>

#ifndef IOPRIO_WHO_PROCESS
#define IOPRIO_WHO_PROCESS 1
#endif
#ifndef IOPRIO_CLASS_BE
#define IOPRIO_CLASS_BE 2
#endif
#ifndef IOPRIO_CLASS_IDLE
#define IOPRIO_CLASS_IDLE 3
#endif
#ifndef IOPRIO_CLASS_SHIFT
#define IOPRIO_CLASS_SHIFT 13
#endif

int32_t sweepwt_set_low_io_prio(void) {
#ifdef SYS_ioprio_set
    /* Try IDLE class first; fall back to lowest best-effort (BE, 7) if unprivileged. */
    long rc = syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, 0, (IOPRIO_CLASS_IDLE << IOPRIO_CLASS_SHIFT));
    if (rc == 0) {
        return 0;
    }
    rc = syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, 0, (IOPRIO_CLASS_BE << IOPRIO_CLASS_SHIFT) | 7);
    if (rc == 0) {
        return 0;
    }
#endif
    (void)setpriority(PRIO_PROCESS, 0, 10);
    return 0;
}

int32_t sweepwt_clear_low_io_prio(void) {
    return 0;
}

/* Unused Windows symbol stubs (never called on Linux). */
uint64_t sweepwt_bloom_new(void) { return 0; }
void sweepwt_bloom_free(uint64_t h) { (void)h; }
void sweepwt_bloom_set(uint64_t h, uint64_t fid) { (void)h; (void)fid; }
int32_t sweepwt_win_resolve_root(const uint8_t *p, size_t n, uint8_t *out, size_t cap, uint64_t *written, uint64_t *vol_out, uint64_t *fid_out) {
    (void)p; (void)n; (void)out; (void)cap;
    if (written) *written = 0;
    if (vol_out) *vol_out = 0;
    if (fid_out) *fid_out = 0;
    return -1;
}
int32_t sweepwt_win_exists(const uint8_t *p, size_t n) {
    (void)p; (void)n; return 0;
}
uint64_t sweepwt_win_dir_open(const uint8_t *p, size_t n, uint64_t *vol_out, int32_t *err_out) {
    (void)p; (void)n; if (vol_out) *vol_out = 0; if (err_out) *err_out = 3; return 0;
}
int32_t sweepwt_win_dir_read_chunk(uint64_t handle, uint8_t *out, size_t cap, uint64_t *written_out) {
    (void)handle; (void)out; (void)cap; if (written_out) *written_out = 0; return -1;
}
int32_t sweepwt_win_dir_read_chunk_ex(uint64_t handle, uint8_t *out, size_t cap, uint64_t *written_out, uint64_t bloom, uint32_t stat_files, uint32_t skip_file_names) {
    (void)handle; (void)out; (void)cap; (void)bloom; (void)stat_files; (void)skip_file_names;
    if (written_out) *written_out = 0;
    return -1;
}
int32_t sweepwt_win_dir_read_wt(uint64_t handle, uint8_t *out, size_t cap, uint64_t *written_out, uint32_t *has_git_io, int64_t *max_written_io) {
    (void)handle; (void)out; (void)cap; (void)has_git_io; (void)max_written_io;
    if (written_out) *written_out = 0;
    return -1;
}
int32_t sweepwt_win_stat_child(uint64_t handle, const uint8_t *name, size_t name_len, uint32_t need_comp, uint64_t *log_io, uint64_t *alloc_io, uint64_t *nlink_out) {
    (void)handle; (void)name; (void)name_len; (void)need_comp; (void)log_io; (void)alloc_io;
    if (nlink_out) *nlink_out = 1;
    return -1;
}
void sweepwt_win_dir_close(uint64_t handle) {
    (void)handle;
}

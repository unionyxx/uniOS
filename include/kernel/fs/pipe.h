#include <kernel/process.h>

// Writes of at most PIPE_BUF bytes are atomic (never split or interleaved).
#define PIPE_BUF 4096
// Bytes of buffering per pipe (allocated when the pipe is created).
#define PIPE_BUFFER_SIZE 65536
// Shell pipelines with several stages plus GUI/app pipes exhausted the old
// cap of 8; running out left pipe() failing spuriously under load.
#define MAX_PIPES 64

struct Pipe
{
    bool in_use;
    uint64_t read_pos;
    uint64_t write_pos;
    uint64_t count; // Bytes in buffer
    bool write_closed;
    bool read_closed;
    WaitQueue data_wait;
    WaitQueue space_wait;
};

struct VNode;

void pipe_init();
int pipe_create(); // Returns pipe ID, or -errno
// One vnode per end; closing it (its last file) closes that end.
struct VNode *pipe_get_vnode(int pipe_id, bool is_write);
// Creates a pipe and installs both ends in the current process: fds[0] is
// the read end, fds[1] the write end. Returns 0 or -errno.
int pipe_create_fds(int fds[2], bool cloexec);


#include <kernel/fs/vfs.h>
#include <kernel/ktest.h>
#include <kernel/net/sockfd.h>
#include <kernel/process.h>
#include <libk/kstring.h>
#include <sys/un.h>
#include <uapi/dirent.h>
#include <uapi/errno.h>
#include <uapi/fcntl.h>

extern "C" int64_t sys_memfd_create(const char *name, unsigned int flags);

namespace {

socklen_t abstract_address(sockaddr_un *address, const char *name)
{
    kstring::zero_memory(address, sizeof(*address));
    address->sun_family = AF_UNIX;
    const size_t len = kstring::strlen(name);
    kstring::memcpy(address->sun_path + 1, name, len);
    return static_cast<socklen_t>(sizeof(sa_family_t) + len + 1);
}

socklen_t pathname_address(sockaddr_un *address, const char *path)
{
    kstring::zero_memory(address, sizeof(*address));
    address->sun_family = AF_UNIX;
    const size_t len = kstring::strlen(path);
    kstring::memcpy(address->sun_path, path, len + 1);
    return static_cast<socklen_t>(sizeof(sa_family_t) + len + 1);
}

bool directory_has_socket(const char *name, uint64_t ino)
{
    const int fd = vfs_open("/tmp", O_RDONLY | O_DIRECTORY);
    if (fd < 0)
        return false;
    File *file = fd_get(fd);
    if (!file) {
        vfs_close(fd);
        return false;
    }

    bool found = false;
    uint8_t buffer[4096];
    while (!found) {
        const int64_t bytes = vfs_file_getdents(file, buffer, sizeof(buffer));
        if (bytes <= 0)
            break;
        size_t offset = 0;
        while (offset + offsetof(dirent, d_name) < static_cast<size_t>(bytes)) {
            auto *entry = reinterpret_cast<dirent *>(buffer + offset);
            if (entry->d_reclen < offsetof(dirent, d_name) + 1 || offset + entry->d_reclen > static_cast<size_t>(bytes))
                break;
            if (entry->d_type == DT_SOCK && entry->d_ino == ino && kstring::strcmp(entry->d_name, name) == 0) {
                found = true;
                break;
            }
            offset += entry->d_reclen;
        }
    }
    file_release(file);
    vfs_close(fd);
    return found;
}

void rights_control(void *buffer, int fd, size_t count = 1)
{
    kstring::zero_memory(buffer, CMSG_SPACE(count * sizeof(int)));
    auto *cmsg = static_cast<cmsghdr *>(buffer);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(count * sizeof(int));
    int *fds = reinterpret_cast<int *>(CMSG_DATA(cmsg));
    for (size_t i = 0; i < count; i++)
        fds[i] = fd;
}

} // namespace

KTEST(unix_stream_abstract_lifecycle)
{
    KTEST_EXPECT_EQ(sockfd_create(AF_UNIX, SOCK_STREAM, 1), -EPROTONOSUPPORT);
    KTEST_EXPECT_EQ(sockfd_create(AF_UNIX, SOCK_RAW, 0), -ESOCKTNOSUPPORT);

    const int64_t listener = sockfd_create(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    const int64_t client = sockfd_create(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    KTEST_EXPECT(listener >= 3 && client >= 3);

    sockaddr_un address;
    const socklen_t address_len = abstract_address(&address, "ktest-unix-stream");
    const auto *sa = reinterpret_cast<const sockaddr *>(&address);
    KTEST_EXPECT_EQ(sockfd_bind(listener, sa, address_len), 0);
    KTEST_EXPECT_EQ(sockfd_bind(client, sa, address_len), -EADDRINUSE);
    KTEST_EXPECT_EQ(sockfd_listen(listener, 1), 0);
    KTEST_EXPECT_EQ(sockfd_accept(listener, nullptr, nullptr, SOCK_NONBLOCK), -EAGAIN);
    KTEST_EXPECT_EQ(sockfd_connect(client, sa, address_len), 0);
    KTEST_EXPECT_EQ(sockfd_sendto(client, "abc", 3, MSG_NOSIGNAL, nullptr, 0), 3);

    const int64_t accepted = sockfd_accept(listener, nullptr, nullptr, SOCK_NONBLOCK);
    KTEST_EXPECT(accepted >= 3);
    char buffer[8] = {};
    KTEST_EXPECT_EQ(sockfd_recvfrom(accepted, buffer, 2, 0, nullptr, nullptr), 2);
    KTEST_EXPECT_EQ(kstring::memcmp(buffer, "ab", 2), 0);
    KTEST_EXPECT_EQ(sockfd_recvfrom(accepted, buffer, 2, 0, nullptr, nullptr), 1);
    KTEST_EXPECT_EQ(buffer[0], 'c');
    KTEST_EXPECT_EQ(sockfd_sendto(accepted, "xy", 2, MSG_NOSIGNAL, nullptr, 0), 2);
    KTEST_EXPECT_EQ(sockfd_recvfrom(client, buffer, 2, 0, nullptr, nullptr), 2);
    KTEST_EXPECT_EQ(kstring::memcmp(buffer, "xy", 2), 0);

    sockaddr_un local;
    socklen_t local_len = sizeof(local);
    KTEST_EXPECT_EQ(sockfd_getsockname(listener, reinterpret_cast<sockaddr *>(&local), &local_len), 0);
    KTEST_EXPECT_EQ(local_len, address_len);
    KTEST_EXPECT_EQ(kstring::memcmp(local.sun_path, address.sun_path, address_len - sizeof(sa_family_t)), 0);
    sockaddr_un peer;
    socklen_t peer_len = sizeof(peer);
    KTEST_EXPECT_EQ(sockfd_getpeername(accepted, reinterpret_cast<sockaddr *>(&peer), &peer_len), 0);
    KTEST_EXPECT_EQ(peer_len, static_cast<socklen_t>(sizeof(sa_family_t)));

    KTEST_EXPECT_EQ(sockfd_shutdown(client, SHUT_WR), 0);
    KTEST_EXPECT_EQ(sockfd_recvfrom(accepted, buffer, 1, 0, nullptr, nullptr), 0);
    KTEST_EXPECT_EQ(vfs_close(client), 0);
    KTEST_EXPECT_EQ(sockfd_sendto(accepted, "z", 1, MSG_NOSIGNAL, nullptr, 0), -EPIPE);
    KTEST_EXPECT_EQ(vfs_close(accepted), 0);
    KTEST_EXPECT_EQ(vfs_close(listener), 0);

    // Abstract names disappear with the final descriptor, not with accept.
    const int64_t rebound = sockfd_create(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    KTEST_EXPECT(rebound >= 3);
    KTEST_EXPECT_EQ(sockfd_bind(rebound, sa, address_len), 0);
    KTEST_EXPECT_EQ(vfs_close(rebound), 0);
}

KTEST(unix_pathname_vfs_and_stream)
{
    constexpr char path[] = "/tmp/ktest-unix-path-stream";
    vfs_unlink(path);

    const int64_t listener = sockfd_create(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    const int64_t client = sockfd_create(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    const int64_t probe = sockfd_create(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    KTEST_EXPECT(listener >= 3 && client >= 3 && probe >= 3);

    sockaddr_un address;
    const socklen_t address_len = pathname_address(&address, path);
    const auto *sa = reinterpret_cast<const sockaddr *>(&address);
    Process *process = process_get_current();
    uid_t saved_uid = 0;
    gid_t saved_gid = 0;
    mode_t saved_umask = 0;
    if (process) {
        saved_uid = process->uid;
        saved_gid = process->gid;
        saved_umask = process->umask;
        process->uid = 42;
        process->gid = 43;
        process->umask = 027;
    }
    KTEST_EXPECT_EQ(sockfd_bind(listener, sa, address_len), 0);
    if (process) {
        process->uid = saved_uid;
        process->gid = saved_gid;
        process->umask = saved_umask;
    }
    KTEST_EXPECT_EQ(sockfd_bind(client, sa, address_len), -EADDRINUSE);

    struct stat named_stat = {};
    struct stat descriptor_stat = {};
    KTEST_EXPECT_EQ(vfs_stat(path, &named_stat), 0);
    KTEST_EXPECT(S_ISSOCK(named_stat.st_mode));
    KTEST_EXPECT_EQ(vfs_fstat(listener, &descriptor_stat), 0);
    KTEST_EXPECT(named_stat.st_ino != descriptor_stat.st_ino);
    KTEST_EXPECT(directory_has_socket("ktest-unix-path-stream", named_stat.st_ino));
    KTEST_EXPECT_EQ(vfs_open(path, O_RDONLY), -ENXIO);
    if (process) {
        KTEST_EXPECT_EQ(named_stat.st_uid, 42);
        KTEST_EXPECT_EQ(named_stat.st_gid, 43);
        KTEST_EXPECT_EQ(named_stat.st_mode, S_IFSOCK | 0750);
    }

    KTEST_EXPECT_EQ(sockfd_listen(listener, 2), 0);
    KTEST_EXPECT_EQ(sockfd_connect(client, sa, address_len), 0);
    KTEST_EXPECT_EQ(sockfd_sendto(client, "abc", 3, MSG_NOSIGNAL, nullptr, 0), 3);
    const int64_t accepted = sockfd_accept(listener, nullptr, nullptr, SOCK_NONBLOCK);
    KTEST_EXPECT(accepted >= 3);

    // The name, listener and connected endpoints have independent lifetimes.
    KTEST_EXPECT_EQ(vfs_unlink(path), 0);
    char data[4] = {};
    KTEST_EXPECT_EQ(sockfd_recvfrom(accepted, data, 3, 0, nullptr, nullptr), 3);
    KTEST_EXPECT_EQ(kstring::memcmp(data, "abc", 3), 0);
    KTEST_EXPECT_EQ(sockfd_connect(probe, sa, address_len), -ENOENT);

    const int64_t rebound = sockfd_create(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    KTEST_EXPECT(rebound >= 3);
    KTEST_EXPECT_EQ(sockfd_bind(rebound, sa, address_len), 0);
    KTEST_EXPECT_EQ(vfs_close(listener), 0);
    KTEST_EXPECT_EQ(sockfd_sendto(accepted, "z", 1, MSG_NOSIGNAL, nullptr, 0), 1);
    KTEST_EXPECT_EQ(sockfd_recvfrom(client, data, 1, 0, nullptr, nullptr), 1);
    KTEST_EXPECT_EQ(data[0], 'z');
    KTEST_EXPECT_EQ(vfs_close(accepted), 0);
    KTEST_EXPECT_EQ(vfs_close(client), 0);

    // Closing the bound descriptor leaves a socket vnode whose target refuses
    // new connections. Only unlink makes the name available again.
    KTEST_EXPECT_EQ(vfs_close(rebound), 0);
    KTEST_EXPECT_EQ(vfs_stat(path, &named_stat), 0);
    KTEST_EXPECT(S_ISSOCK(named_stat.st_mode));
    KTEST_EXPECT_EQ(sockfd_connect(probe, sa, address_len), -ECONNREFUSED);
    KTEST_EXPECT_EQ(sockfd_bind(probe, sa, address_len), -EADDRINUSE);
    KTEST_EXPECT_EQ(vfs_unlink(path), 0);
    KTEST_EXPECT_EQ(sockfd_bind(probe, sa, address_len), 0);
    KTEST_EXPECT_EQ(vfs_close(probe), 0);
    KTEST_EXPECT_EQ(vfs_unlink(path), 0);
}

KTEST(unix_pathname_datagram_unlink_and_permissions)
{
    constexpr char path[] = "/tmp/ktest-unix-path-dgram";
    vfs_unlink(path);

    const int64_t server = sockfd_create(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    const int64_t client = sockfd_create(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    const int64_t sender = sockfd_create(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    KTEST_EXPECT(server >= 3 && client >= 3 && sender >= 3);
    sockaddr_un address;
    const socklen_t address_len = pathname_address(&address, path);
    const auto *sa = reinterpret_cast<const sockaddr *>(&address);
    KTEST_EXPECT_EQ(sockfd_bind(server, sa, address_len), 0);
    KTEST_EXPECT_EQ(sockfd_connect(client, sa, address_len), 0);
    KTEST_EXPECT_EQ(sockfd_sendto(client, "one", 3, 0, nullptr, 0), 3);
    KTEST_EXPECT_EQ(sockfd_sendto(sender, "x", 1, 0, sa, address_len), 1);

    char data[4] = {};
    KTEST_EXPECT_EQ(sockfd_recvfrom(server, data, sizeof(data), 0, nullptr, nullptr), 3);
    KTEST_EXPECT_EQ(kstring::memcmp(data, "one", 3), 0);
    KTEST_EXPECT_EQ(sockfd_recvfrom(server, data, sizeof(data), 0, nullptr, nullptr), 1);
    KTEST_EXPECT_EQ(data[0], 'x');

    KTEST_EXPECT_EQ(vfs_unlink(path), 0);
    KTEST_EXPECT_EQ(sockfd_sendto(client, "ok", 2, 0, nullptr, 0), 2);
    KTEST_EXPECT_EQ(sockfd_recvfrom(server, data, sizeof(data), 0, nullptr, nullptr), 2);
    KTEST_EXPECT_EQ(kstring::memcmp(data, "ok", 2), 0);
    KTEST_EXPECT_EQ(sockfd_sendto(sender, "m", 1, 0, sa, address_len), -ENOENT);

    const int64_t stale = sockfd_create(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    KTEST_EXPECT(stale >= 3);
    KTEST_EXPECT_EQ(sockfd_bind(stale, sa, address_len), 0);
    KTEST_EXPECT_EQ(vfs_close(stale), 0);
    KTEST_EXPECT_EQ(vfs_chmod(path, 0), 0);

    Process *process = process_get_current();
    if (process) {
        const uid_t saved_uid = process->uid;
        const gid_t saved_gid = process->gid;
        process->uid = 12345;
        process->gid = 12345;
        KTEST_EXPECT_EQ(sockfd_sendto(sender, "p", 1, 0, sa, address_len), -EACCES);
        process->uid = saved_uid;
        process->gid = saved_gid;
    }
    KTEST_EXPECT_EQ(sockfd_sendto(sender, "s", 1, 0, sa, address_len), -ECONNREFUSED);
    KTEST_EXPECT_EQ(vfs_unlink(path), 0);

    const int64_t rebound = sockfd_create(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    KTEST_EXPECT(rebound >= 3);
    KTEST_EXPECT_EQ(sockfd_bind(rebound, sa, address_len), 0);
    KTEST_EXPECT_EQ(vfs_close(rebound), 0);
    KTEST_EXPECT_EQ(vfs_unlink(path), 0);
    KTEST_EXPECT_EQ(vfs_close(sender), 0);
    KTEST_EXPECT_EQ(vfs_close(client), 0);
    KTEST_EXPECT_EQ(vfs_close(server), 0);
}

KTEST(unix_pathname_address_validation)
{
    const int64_t socket = sockfd_create(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    KTEST_EXPECT(socket >= 3);
    sockaddr_un address;
    kstring::zero_memory(&address, sizeof(address));
    address.sun_family = AF_UNIX;
    kstring::memset(address.sun_path, 'x', sizeof(address.sun_path));
    KTEST_EXPECT_EQ(sockfd_bind(socket, reinterpret_cast<sockaddr *>(&address), sizeof(address)), -ENAMETOOLONG);
    KTEST_EXPECT_EQ(sockfd_bind(socket, reinterpret_cast<sockaddr *>(&address), sizeof(address) + 1), -ENAMETOOLONG);

    const socklen_t valid_len = pathname_address(&address, "/ktest-unixfs-unsupported");
    KTEST_EXPECT_EQ(sockfd_bind(socket, reinterpret_cast<sockaddr *>(&address), valid_len), -EOPNOTSUPP);
    KTEST_EXPECT_EQ(vfs_close(socket), 0);
}

KTEST(unix_datagram_binary_names_and_records)
{
    const int64_t first = sockfd_create(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    const int64_t second = sockfd_create(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    KTEST_EXPECT(first >= 3 && second >= 3);

    sockaddr_un one = {};
    sockaddr_un two = {};
    one.sun_family = two.sun_family = AF_UNIX;
    one.sun_path[0] = two.sun_path[0] = '\0';
    one.sun_path[1] = two.sun_path[1] = 'a';
    one.sun_path[2] = two.sun_path[2] = '\0';
    one.sun_path[3] = 'x';
    two.sun_path[3] = 'y';
    constexpr socklen_t len = sizeof(sa_family_t) + 4;
    KTEST_EXPECT_EQ(sockfd_bind(first, reinterpret_cast<sockaddr *>(&one), len), 0);
    KTEST_EXPECT_EQ(sockfd_bind(second, reinterpret_cast<sockaddr *>(&two), len), 0);
    KTEST_EXPECT_EQ(sockfd_bind(second, reinterpret_cast<sockaddr *>(&one), len), -EADDRINUSE);
    KTEST_EXPECT_EQ(sockfd_connect(second, reinterpret_cast<sockaddr *>(&one), len), 0);

    KTEST_EXPECT_EQ(sockfd_sendto(second, "abc", 3, 0, nullptr, 0), 3);
    char data[4] = {};
    size_t control_len = 0;
    int message_flags = 0;
    KTEST_EXPECT_EQ(
        sockfd_recvmsg(first, data, 2, MSG_PEEK | MSG_TRUNC, nullptr, nullptr, nullptr, &control_len, &message_flags),
        3);
    KTEST_EXPECT_EQ(message_flags, MSG_TRUNC);
    KTEST_EXPECT_EQ(kstring::memcmp(data, "ab", 2), 0);
    control_len = 0;
    message_flags = 0;
    KTEST_EXPECT_EQ(sockfd_recvmsg(first, data, 3, 0, nullptr, nullptr, nullptr, &control_len, &message_flags), 3);
    KTEST_EXPECT_EQ(kstring::memcmp(data, "abc", 3), 0);

    // Zero-length datagrams are records, not EOF or an empty-queue result.
    KTEST_EXPECT_EQ(sockfd_sendto(second, "", 0, 0, nullptr, 0), 0);
    KTEST_EXPECT_EQ(sockfd_recvfrom(first, data, sizeof(data), 0, nullptr, nullptr), 0);
    KTEST_EXPECT_EQ(sockfd_recvfrom(first, data, sizeof(data), 0, nullptr, nullptr), -EAGAIN);

    KTEST_EXPECT_EQ(vfs_close(first), 0);
    KTEST_EXPECT_EQ(sockfd_sendto(second, "z", 1, 0, nullptr, 0), -ECONNREFUSED);
    KTEST_EXPECT_EQ(vfs_close(second), 0);
}

KTEST(unix_scm_rights_validation_peek_and_truncation)
{
    const int64_t server = sockfd_create(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    const int64_t client = sockfd_create(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    const int64_t memfd = sys_memfd_create(nullptr, 0);
    KTEST_EXPECT(server >= 3);
    KTEST_EXPECT(client >= 3);
    KTEST_EXPECT(memfd >= 3);
    sockaddr_un address;
    const socklen_t address_len = abstract_address(&address, "ktest-unix-rights");
    KTEST_EXPECT_EQ(sockfd_bind(server, reinterpret_cast<sockaddr *>(&address), address_len), 0);
    KTEST_EXPECT_EQ(sockfd_connect(client, reinterpret_cast<sockaddr *>(&address), address_len), 0);
    KTEST_EXPECT_EQ(vfs_write(memfd, "abcd", 4), 4);
    KTEST_EXPECT_EQ(vfs_seek(memfd, 0, SEEK_SET), 0);
    File *original = fd_get(memfd);
    KTEST_EXPECT(original != nullptr);

    uint64_t control[(CMSG_SPACE(2 * sizeof(int)) + sizeof(uint64_t) - 1) / sizeof(uint64_t)];
    rights_control(control, -1);
    KTEST_EXPECT_EQ(sockfd_sendmsg(client, "x", 1, 0, nullptr, 0, control, CMSG_SPACE(sizeof(int))), -EBADF);
    rights_control(control, client);
    KTEST_EXPECT_EQ(sockfd_sendmsg(client, "x", 1, 0, nullptr, 0, control, CMSG_SPACE(sizeof(int))), -EOPNOTSUPP);
    char data[4] = {};
    KTEST_EXPECT_EQ(sockfd_recvfrom(server, data, sizeof(data), 0, nullptr, nullptr), -EAGAIN);

    // Two references to one description arrive as independent descriptors.
    // Only one fits, so the other is closed and MSG_CTRUNC is reported.
    rights_control(control, memfd, 2);
    KTEST_EXPECT_EQ(sockfd_sendmsg(client, "d", 1, 0, nullptr, 0, control, CMSG_SPACE(2 * sizeof(int))), 1);
    uint64_t output[(CMSG_SPACE(2 * sizeof(int)) + sizeof(uint64_t) - 1) / sizeof(uint64_t)] = {};
    size_t output_len = CMSG_LEN(sizeof(int));
    int message_flags = 0;
    KTEST_EXPECT_EQ(sockfd_recvmsg(server, data, 1, 0, nullptr, nullptr, output, &output_len, &message_flags), 1);
    KTEST_EXPECT_EQ(message_flags, MSG_CTRUNC);
    KTEST_EXPECT_EQ(output_len, CMSG_LEN(sizeof(int)));
    auto *cmsg = reinterpret_cast<cmsghdr *>(output);
    int received = -1;
    kstring::memcpy(&received, CMSG_DATA(cmsg), sizeof(received));
    KTEST_EXPECT(received >= 3);
    File *received_file = fd_get(received);
    KTEST_EXPECT(received_file == original);
    KTEST_EXPECT_EQ(vfs_read(received, data, 2), 2);
    KTEST_EXPECT_EQ(original->offset, 2ULL);
    file_release(received_file);
    KTEST_EXPECT_EQ(vfs_close(received), 0);

    // Peeking installs an independent reference and leaves the queued one.
    rights_control(control, memfd);
    KTEST_EXPECT_EQ(sockfd_sendmsg(client, "p", 1, 0, nullptr, 0, control, CMSG_SPACE(sizeof(int))), 1);
    output_len = sizeof(output);
    message_flags = 0;
    KTEST_EXPECT_EQ(sockfd_recvmsg(server, data, 1, MSG_PEEK | MSG_CMSG_CLOEXEC, nullptr, nullptr, output, &output_len,
                                   &message_flags),
                    1);
    int peeked = -1;
    kstring::memcpy(&peeked, CMSG_DATA(reinterpret_cast<cmsghdr *>(output)), sizeof(peeked));
    KTEST_EXPECT(peeked >= 3);
    Process *process = process_get_current();
    KTEST_EXPECT((process->fdtab->fds[peeked].flags & FD_CLOEXEC) != 0);
    output_len = sizeof(output);
    KTEST_EXPECT_EQ(sockfd_recvmsg(server, data, 1, 0, nullptr, nullptr, output, &output_len, &message_flags), 1);
    int consumed = -1;
    kstring::memcpy(&consumed, CMSG_DATA(reinterpret_cast<cmsghdr *>(output)), sizeof(consumed));
    KTEST_EXPECT(consumed >= 3 && consumed != peeked);
    File *peeked_file = fd_get(peeked);
    File *consumed_file = fd_get(consumed);
    KTEST_EXPECT(peeked_file == original && consumed_file == original);
    file_release(peeked_file);
    file_release(consumed_file);
    KTEST_EXPECT_EQ(vfs_close(peeked), 0);
    KTEST_EXPECT_EQ(vfs_close(consumed), 0);

    file_release(original);
    KTEST_EXPECT_EQ(vfs_close(memfd), 0);
    KTEST_EXPECT_EQ(vfs_close(client), 0);
    KTEST_EXPECT_EQ(vfs_close(server), 0);
}

KTEST(unix_scm_rights_emfile_leaves_message_queued)
{
    const int64_t server = sockfd_create(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    const int64_t client = sockfd_create(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    const int64_t memfd = sys_memfd_create(nullptr, 0);
    KTEST_EXPECT(server >= 3);
    KTEST_EXPECT(client >= 3);
    KTEST_EXPECT(memfd >= 3);
    sockaddr_un address;
    const socklen_t address_len = abstract_address(&address, "ktest-unix-emfile");
    KTEST_EXPECT_EQ(sockfd_bind(server, reinterpret_cast<sockaddr *>(&address), address_len), 0);
    KTEST_EXPECT_EQ(sockfd_connect(client, reinterpret_cast<sockaddr *>(&address), address_len), 0);

    uint64_t control[(CMSG_SPACE(sizeof(int)) + sizeof(uint64_t) - 1) / sizeof(uint64_t)];
    rights_control(control, memfd);
    KTEST_EXPECT_EQ(sockfd_sendmsg(client, "q", 1, 0, nullptr, 0, control, CMSG_SPACE(sizeof(int))), 1);

    int duplicates[MAX_OPEN_FILES];
    int duplicate_count = 0;
    for (int fd = 0; fd < MAX_OPEN_FILES; fd++)
        duplicates[fd] = -1;
    for (;;) {
        const int fd = fd_dup(memfd, 0, false);
        if (fd == -EMFILE)
            break;
        KTEST_EXPECT(fd >= 0);
        duplicates[duplicate_count++] = fd;
    }

    uint64_t output[(CMSG_SPACE(sizeof(int)) + sizeof(uint64_t) - 1) / sizeof(uint64_t)] = {};
    size_t output_len = sizeof(output);
    char data = 0;
    KTEST_EXPECT_EQ(sockfd_recvmsg(server, &data, 1, 0, nullptr, nullptr, output, &output_len, nullptr), -EMFILE);
    KTEST_EXPECT_EQ(data, 0);

    KTEST_EXPECT(duplicate_count > 0);
    const int freed = duplicates[--duplicate_count];
    duplicates[duplicate_count] = -1;
    KTEST_EXPECT_EQ(vfs_close(freed), 0);
    output_len = sizeof(output);
    KTEST_EXPECT_EQ(sockfd_recvmsg(server, &data, 1, 0, nullptr, nullptr, output, &output_len, nullptr), 1);
    KTEST_EXPECT_EQ(data, 'q');
    int received = -1;
    kstring::memcpy(&received, CMSG_DATA(reinterpret_cast<cmsghdr *>(output)), sizeof(received));
    KTEST_EXPECT(received >= 3);
    KTEST_EXPECT_EQ(vfs_close(received), 0);

    for (int i = 0; i < duplicate_count; i++)
        KTEST_EXPECT_EQ(vfs_close(duplicates[i]), 0);
    KTEST_EXPECT_EQ(vfs_close(memfd), 0);
    KTEST_EXPECT_EQ(vfs_close(client), 0);
    KTEST_EXPECT_EQ(vfs_close(server), 0);
}

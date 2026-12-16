#include <kernel/fs/vfs.h>
#include <kernel/ktest.h>
#include <kernel/net/sockfd.h>
#include <kernel/process.h>
#include <libk/kstring.h>
#include <sys/un.h>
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

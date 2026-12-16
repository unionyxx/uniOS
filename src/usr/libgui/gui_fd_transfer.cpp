#include "gui_fd_transfer.h"

#include <errno.h>
#include <sys/time.h>
#include <unistd.h>

int gui_wm_transfer_fd(int fd)
{
    const int socket_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (socket_fd < 0)
        return -1;

    int result = -1;
    int saved_error = 0;
    sockaddr_un service;
    const socklen_t service_len = gui_wm_fd_service_address(&service);
    do {
        const timeval timeout = {.tv_sec = 1, .tv_usec = 0};
        if (setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0)
            break;

        GuiWmFdRequest request = {.magic = GUI_WM_FD_PROTOCOL_MAGIC, .version = GUI_WM_FD_PROTOCOL_VERSION};
        iovec payload = {.iov_base = &request, .iov_len = sizeof(request)};
        uint64_t control[(CMSG_SPACE(sizeof(int)) + sizeof(uint64_t) - 1) / sizeof(uint64_t)] = {};
        auto *cmsg = reinterpret_cast<cmsghdr *>(control);
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        memcpy(CMSG_DATA(cmsg), &fd, sizeof(fd));

        msghdr message = {};
        message.msg_name = &service;
        message.msg_namelen = service_len;
        message.msg_iov = &payload;
        message.msg_iovlen = 1;
        message.msg_control = control;
        message.msg_controllen = sizeof(control);
        if (sendmsg(socket_fd, &message, MSG_DONTWAIT) != static_cast<ssize_t>(sizeof(request)))
            break;

        GuiWmFdReply reply = {};
        sockaddr_un source;
        socklen_t source_len = sizeof(source);
        const ssize_t received =
            recvfrom(socket_fd, &reply, sizeof(reply), 0, reinterpret_cast<sockaddr *>(&source), &source_len);
        if (received != static_cast<ssize_t>(sizeof(reply)))
            break;
        if (source_len != service_len || memcmp(&source, &service, service_len) != 0 ||
            reply.magic != GUI_WM_FD_PROTOCOL_MAGIC || reply.version != GUI_WM_FD_PROTOCOL_VERSION) {
            saved_error = EPROTO;
            break;
        }
        if (reply.error != 0) {
            saved_error = reply.error;
            break;
        }
        if (reply.fd < 0) {
            saved_error = EIO;
            break;
        }
        result = reply.fd;
    } while (false);

    if (result < 0 && saved_error == 0)
        saved_error = errno;
    close(socket_fd);
    if (result < 0)
        errno = saved_error;
    return result;
}

#include "wm_fd_server.h"

#include <errno.h>
#include <unistd.h>

#include "../libgui/gui_fd_transfer.h"
#include "log.h"

namespace {

int g_fd_server = -1;

bool reply_to(const sockaddr_un &source, socklen_t source_len, int fd, int error)
{
    GuiWmFdReply reply = {
        .magic = GUI_WM_FD_PROTOCOL_MAGIC,
        .version = GUI_WM_FD_PROTOCOL_VERSION,
        .fd = fd,
        .error = error,
    };
    return sendto(g_fd_server, &reply, sizeof(reply), MSG_DONTWAIT, reinterpret_cast<const sockaddr *>(&source),
                  source_len) == static_cast<ssize_t>(sizeof(reply));
}

} // namespace

int wm_fd_server_start()
{
    if (g_fd_server >= 0)
        return 0;
    g_fd_server = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (g_fd_server < 0)
        return -1;
    sockaddr_un address;
    const socklen_t address_len = gui_wm_fd_service_address(&address);
    if (bind(g_fd_server, reinterpret_cast<const sockaddr *>(&address), address_len) == 0)
        return 0;

    const int error = errno;
    close(g_fd_server);
    g_fd_server = -1;
    errno = error;
    return -1;
}

void wm_fd_server_poll()
{
    if (g_fd_server < 0)
        return;

    // Bound compositor work per frame even if a client floods the endpoint.
    for (unsigned budget = 0; budget < 8; budget++) {
        GuiWmFdRequest request = {};
        iovec payload = {.iov_base = &request, .iov_len = sizeof(request)};
        uint64_t control[(CMSG_SPACE(sizeof(int)) + sizeof(uint64_t) - 1) / sizeof(uint64_t)] = {};
        sockaddr_un source = {};
        msghdr message = {};
        message.msg_name = &source;
        message.msg_namelen = sizeof(source);
        message.msg_iov = &payload;
        message.msg_iovlen = 1;
        message.msg_control = control;
        message.msg_controllen = sizeof(control);

        const ssize_t received = recvmsg(g_fd_server, &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (received < 0) {
            if (errno != EAGAIN && errno != EINTR)
                LOG_ERROR("wm", "fd service receive failed: %s", strerror(errno));
            if (errno == EINTR)
                continue;
            break;
        }

        int fd = -1;
        int error = EINVAL;
        const cmsghdr *cmsg = CMSG_FIRSTHDR(&message);
        if (received == static_cast<ssize_t>(sizeof(request)) && request.magic == GUI_WM_FD_PROTOCOL_MAGIC &&
            request.version == GUI_WM_FD_PROTOCOL_VERSION && message.msg_flags == 0 && cmsg &&
            cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
            cmsg->cmsg_len == CMSG_LEN(sizeof(int))) {
            memcpy(&fd, CMSG_DATA(cmsg), sizeof(fd));
            if (fd >= 0)
                error = 0;
        }
        if (fd < 0)
            error = message.msg_flags != 0 ? E2BIG : EINVAL;

        const int reply_fd = error == 0 ? fd : -1;
        if (!reply_to(source, message.msg_namelen, reply_fd, error)) {
            LOG_ERROR("wm", "fd service reply failed: %s", strerror(errno));
            if (fd >= 0)
                close(fd);
        } else if (error != 0 && fd >= 0) {
            close(fd);
        }
    }
}

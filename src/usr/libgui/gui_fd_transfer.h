#pragma once

#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>

#define GUI_WM_FD_PROTOCOL_MAGIC 0x55464D57u // "WMFU"
#define GUI_WM_FD_PROTOCOL_VERSION 1u

struct GuiWmFdRequest
{
    uint32_t magic;
    uint32_t version;
};

struct GuiWmFdReply
{
    uint32_t magic;
    uint32_t version;
    int32_t fd;
    int32_t error;
};

inline socklen_t gui_wm_fd_service_address(sockaddr_un *address)
{
    static constexpr char name[] = "unios.wm.fd-transfer";
    memset(address, 0, sizeof(*address));
    address->sun_family = AF_UNIX;
    memcpy(address->sun_path + 1, name, sizeof(name) - 1);
    return static_cast<socklen_t>(sizeof(address->sun_family) + sizeof(name));
}

// Send one open file description to the WM and return its WM-local fd, or -1
// with errno set. The caller retains ownership of the descriptor it sent.
int gui_wm_transfer_fd(int fd);

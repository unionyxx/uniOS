#pragma once

struct UnixSocket;
struct VNode;

// Mount the ephemeral AF_UNIX pathname namespace at /tmp.
int unixfs_init();

// Take a socket reference from a named unixfs vnode, or return null for any
// other vnode. The caller must keep the vnode referenced during this call.
[[nodiscard]] UnixSocket *unixfs_socket_from_vnode(VNode *node);

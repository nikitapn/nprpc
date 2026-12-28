// SPDX-License-Identifier: MIT
#pragma once

#include <fcntl.h>
#include <unistd.h>

// pipe2(fds, O_CLOEXEC), which macOS does not have.
inline int pipe_cloexec(int (&fds)[2])
{
#if defined(__APPLE__)
  if (::pipe(fds) != 0)
    return -1;
  for (int fd : fds)
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);
  return 0;
#else
  return ::pipe2(fds, O_CLOEXEC);
#endif
}

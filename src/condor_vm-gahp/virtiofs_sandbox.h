/***************************************************************
 *
 * Copyright (C) 1990-2026, Condor Team, Computer Sciences Department,
 * University of Wisconsin-Madison, WI.
 *
 * Licensed under the Apache License, Version 2.0 (the "License"); you
 * may not use this file except in compliance with the License.  You may
 * obtain a copy of the License at
 *
 *    http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 ***************************************************************/

#ifndef VIRTIOFS_SANDBOX_H
#define VIRTIOFS_SANDBOX_H

// The Linux mount API calls (5.2, and mount_setattr() from 5.12) with
// which condor_virtiofs_launcher builds virtiofsd's root from
// descriptors.  glibc has wrappers for them only from 2.36, and its
// <sys/mount.h> and <linux/mount.h> conflict there, so these call the
// kernel directly, with the constants from <linux/mount.h>.

#include <stdint.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_open_tree
#define SYS_open_tree 428
#endif
#ifndef SYS_move_mount
#define SYS_move_mount 429
#endif
#ifndef SYS_fsopen
#define SYS_fsopen 430
#endif
#ifndef SYS_fsconfig
#define SYS_fsconfig 431
#endif
#ifndef SYS_fsmount
#define SYS_fsmount 432
#endif
#ifndef SYS_close_range
#define SYS_close_range 436
#endif
#ifndef SYS_mount_setattr
#define SYS_mount_setattr 442
#endif

namespace vfs_sandbox {

const unsigned int OPEN_TREE_CLONE_ = 1;
const unsigned int AT_RECURSIVE_ = 0x8000;
const unsigned int MOVE_MOUNT_F_EMPTY_PATH_ = 0x04;
const unsigned int MOVE_MOUNT_T_EMPTY_PATH_ = 0x40;
const unsigned int FSOPEN_CLOEXEC_ = 1;
const unsigned int FSCONFIG_SET_STRING_ = 1;
const unsigned int FSCONFIG_CMD_CREATE_ = 6;
const unsigned int FSMOUNT_CLOEXEC_ = 1;
const uint64_t MOUNT_ATTR_RDONLY_ = 0x01;
const uint64_t MOUNT_ATTR_NOSUID_ = 0x02;
const uint64_t MOUNT_ATTR_NODEV_ = 0x04;
const uint64_t MOUNT_ATTR_NOEXEC_ = 0x08;

struct mount_attr_ {
	uint64_t attr_set;
	uint64_t attr_clr;
	uint64_t propagation;
	uint64_t userns_fd;
};

inline int
open_tree(int dfd, const char *path, unsigned int flags)
{
	return (int)syscall(SYS_open_tree, dfd, path, flags);
}

inline int
move_mount(int from_dfd, const char *from_path, int to_dfd, const char *to_path,
	unsigned int flags)
{
	return (int)syscall(SYS_move_mount, from_dfd, from_path, to_dfd, to_path, flags);
}

inline int
fsopen(const char *fs_name, unsigned int flags)
{
	return (int)syscall(SYS_fsopen, fs_name, flags);
}

inline int
fsconfig(int fd, unsigned int cmd, const char *key, const void *value, int aux)
{
	return (int)syscall(SYS_fsconfig, fd, cmd, key, value, aux);
}

inline int
fsmount(int fd, unsigned int flags, uint64_t attr_flags)
{
	return (int)syscall(SYS_fsmount, fd, flags, (unsigned int)attr_flags);
}

inline int
mount_setattr(int dfd, const char *path, unsigned int flags, uint64_t attr_set)
{
	struct mount_attr_ attr = { attr_set, 0, 0, 0 };
	return (int)syscall(SYS_mount_setattr, dfd, path, flags, &attr, sizeof(attr));
}

inline int
close_range(unsigned int first, unsigned int last)
{
	return (int)syscall(SYS_close_range, first, last, 0);
}

} // namespace vfs_sandbox

#endif

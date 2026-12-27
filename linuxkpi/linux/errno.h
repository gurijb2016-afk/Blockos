/* BlockOS LinuxKPI: errno values. Linux returns -E... from driver code; BlockOS uses the same
 * negative convention in its syscall layer, so drivers' "return -EINVAL;" works unchanged. */
#pragma once
#define EPERM     1
#define ENOENT    2
#define EIO       5
#define ENXIO     6
#define ENOMEM   12
#define EACCES   13
#define EFAULT   14
#define EBUSY    16
#define ENODEV   19
#define EINVAL   22
#define ENOSPC   28
#define ETIMEDOUT 110
#define EOPNOTSUPP 95
#define EAGAIN   11

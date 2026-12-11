/* SPDX-License-Identifier: MIT */
#include <errno.h>
#include <reent.h>
#include <stdio.h>
#include <sys/stdio.h>

extern void __sinit(struct _reent *);

void flockfile(FILE *stream)
{
    struct _reent *context = _REENT;
    if (!_REENT_CLEANUP(context)) __sinit(context);
    _flockfile(stream);
}
void funlockfile(FILE *stream) { _funlockfile(stream); }

/* Mesa diagnostics can request filenames. The SDK provides console and
 * memory streams. The OS file service is reached through sunstone_fs.h. */
int _open_r(struct _reent *context, const char *path, int flags, int mode)
{
    (void)path;
    (void)flags;
    (void)mode;
    context->_errno = ENOSYS;
    return -1;
}

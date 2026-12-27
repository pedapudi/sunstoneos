"""Inspect host directories and FAT images used by file-service checks."""
import os
import subprocess


def directory_names(path):
    return sorted(entry.name for entry in path.iterdir())


def fsck_partition(image, first, sectors):
    """Present exactly the requested 512-byte sectors to fsck.fat at offset zero."""
    # fsck.fat needs a seekable file. A sparse anonymous file keeps the copy in
    # memory and releases it when the last descriptor closes, even on a crash.
    if first < 0 or sectors <= 0:
        raise ValueError(f'invalid partition at {first} for {sectors} sectors')
    size = sectors * 512
    with os.fdopen(os.memfd_create('fat-partition'), 'w+b') as part:
        subprocess.run(['dd', f'if={image}', 'bs=1M', 'iflag=skip_bytes,count_bytes',
                        f'skip={first * 512}', f'count={size}', 'conv=sparse', 'status=none'],
                       stdout=part, check=True)
        fd = part.fileno()
        if os.fstat(fd).st_size != size:
            raise ValueError(f'{image} ends before sector {first + sectors}')
        return subprocess.run(['/usr/sbin/fsck.fat', '-n', f'/proc/self/fd/{fd}'],
                              pass_fds=(fd,), capture_output=True, text=True)

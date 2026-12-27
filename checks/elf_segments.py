"""Loadable parts of a guest image for emulation and relink checks."""


def load_segments(elf):
    """Return the virtual address, memory size and file bytes of every load segment."""
    return [(int(segment['p_vaddr']), int(segment['p_memsz']), segment.data())
            for segment in elf.iter_segments() if segment['p_type'] == 'PT_LOAD']

"""Read shutdown boundaries from the OS definition."""
from pathlib import Path
import re


def quiesce_class(name):
    """The value of quiesce class NAME, by its place in enum os_quiesce_order (apps/os/quiesce.h)."""
    text = (Path(__file__).resolve().parents[1] / 'apps/os/quiesce.h').read_text()
    names = re.search(r'enum os_quiesce_order \{([^}]*)\}', text)[1].replace(' ', '').replace('\n', '').split(',')
    return names.index(name)


def halt_ceiling():
    """The last quiesce class a halt steps (apps/os/cpu-return.c os_stop_supervise): the CPU clock. An image check drives
    os_quiesce_step_to with it as the halt does; a stop to a reset steps on to the PMIC class."""
    return quiesce_class('OS_QUIESCE_CLOCK')

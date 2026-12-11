#!/usr/bin/env python3
"""Resolve the native IOMMU driver's registered operations."""

import re
from pathlib import Path

from capstone import CS_GRP_CALL, CS_GRP_JUMP
from capstone.arm64 import ARM64_OP_IMM


ROOT = Path(__file__).resolve().parents[1]
DRIVER = 'drivers/iommu/a733_iommu_owner.c'
WIRING = 'apps/os/iommu.c'
CONSTRUCTOR = 'a733_iommu_owner_init'
LOCATION = re.compile(r' \(([^:()]+):(\d+)\)')
UNRESOLVED = re.compile(r'(.+)\+(0x[0-9a-f]+) \(([^:()]+):(\d+)\): unresolved (?:br|blr) ')
FIELD = re.compile(r'\bo->ops\.(\w+)\s*\(')


def source_is(filename, path):
    return filename == path or filename.endswith('/' + path) or filename == Path(path).name


def provider(image, root, source):
    """Verify the only linked installer copies the immutable native table."""
    copies = re.findall(r'\bo->ops(?:\.\w+)?\s*=(?!=)\s*([^;]+);', '\n'.join(source))
    if copies != ['*ops']:
        raise ValueError('The IOMMU owner no longer keeps its installed operations unchanged')
    init = image.target(CONSTRUCTOR)
    wiring = (root / WIRING).read_text().splitlines()
    registration = re.compile(r'\ba733_iommu_owner_init\(\s*&iommu\.owner,\s*&ops,\s*NULL\s*\)')
    sites = []
    for function in image.functions.values():
        for instruction in image.instructions(function):
            if CS_GRP_CALL not in instruction.groups and CS_GRP_JUMP not in instruction.groups:
                continue
            target = instruction.operands[-1]
            if target.type != ARM64_OP_IMM or target.imm != init:
                continue
            site = image.site(function.address, instruction.address)
            location = LOCATION.fullmatch(image.location(instruction.address))
            if (not location or not source_is(location[1], WIRING) or
                    not 0 < int(location[2]) <= len(wiring) or
                    not registration.search(wiring[int(location[2]) - 1])):
                raise ValueError(f'Unknown IOMMU operations registration at {site}')
            sites.append(site)
    if len(sites) != 1:
        raise ValueError(f'Expected one native IOMMU constructor call, found {len(sites)}')
    return image.immutable_table('ops@iommu.c').label()


def complete_iommu_spec(image, spec, depths, *, root=ROOT):
    """Resolve indirect calls through the IOMMU owner's installed table."""
    mappings = spec.setdefault('indirect', {})
    source = (root / DRIVER).read_text().splitlines()
    operations = None
    while True:
        report = depths(image, spec)
        added = False
        for error in dict.fromkeys(error for row in report.values() for error in row.get('errors', ())):
            call = UNRESOLVED.match(error)
            if not call:
                continue
            caller, offset, filename, number = call.groups()
            if not source_is(filename, DRIVER) or not 0 < int(number) <= len(source):
                continue
            fields = set(FIELD.findall(source[int(number) - 1]))
            if len(fields) != 1:
                continue
            if operations is None:
                operations = provider(image, root, source)
            sites = mappings.setdefault(caller, {})
            if offset not in sites:
                sites[offset] = [{'table': operations, 'field': fields.pop()}]
                added = True
        if not added:
            return spec, report

"""Inspect the symbols and DWARF layouts of linked images."""
import hashlib
import io
from pathlib import Path

from elf_segments import load_segments
import harness  # Require assertions when the image reader runs standalone.


# One parse per ELF content in a process: the fixtures build a model per case, and each model used to read the symbol table
# several times and walk the whole DWARF (11-15 MB, about 2 s) two to four times. Entries are keyed by the SHA-256 of the
# bytes that were parsed, so a rebuilt image is parsed again; every Image gets its own top-level tables, because fixtures
# add layouts to the image they hold.
_ELF = {}


def _elf(path):
    """The memo entry of the ELF bytes at path."""
    data = Path(path).read_bytes()
    return _ELF.setdefault(hashlib.sha256(data).digest(), {'data': data})


def symbol_table(path):
    """Every .symtab entry of the ELF at path, in file order: (name, value, size, bind, section index)."""
    return _symbol_table(_elf(path))


def _symbol_table(entry):
    if 'symtab' not in entry:
        from elftools.elf.elffile import ELFFile
        entry['symtab'] = tuple((s.name, int(s['st_value']), int(s['st_size']), s['st_info']['bind'], s['st_shndx'])
                                for s in ELFFile(io.BytesIO(entry['data'])).get_section_by_name('.symtab').iter_symbols())
    return entry['symtab']


def _parse(path):
    """Load segments, symbols, functions, variables and every named structure's layouts of the ELF, in one DWARF walk."""
    from elftools.elf.elffile import ELFFile
    from elftools.dwarf.dwarf_expr import DWARFExprParser
    entry = _elf(path)
    if 'image' in entry:
        return entry['image']
    e = ELFFile(io.BytesIO(entry['data']))
    dwarf = e.get_dwarf_info()
    expressions = DWARFExprParser(dwarf.structs)
    parsed = {'segments': load_segments(e), 'symbols': {}, 'functions': {}, 'variables': {}, 'read_only': set(), 'structures': {}, 'enums': {}}
    symbols, functions, variables, structures = (parsed[k] for k in ('symbols', 'functions', 'variables', 'structures'))
    for name, value, _, _, index in _symbol_table(entry):
        symbols.setdefault(name, set()).add(value)
        if isinstance(index, int) and not e.get_section(index)['sh_flags'] & 1:       # SHF_WRITE clear
            parsed['read_only'].add((name, value))
    for cu in dwarf.iter_CUs():
        unit = cu.get_top_DIE().attributes['DW_AT_name'].value.decode()
        for d in cu.iter_DIEs():
            # An out-of-line copy of a function that is also inlined
            # carries its name on the abstract instance it points to.
            if (d.tag == 'DW_TAG_subprogram' and 'DW_AT_name' not in d.attributes and
                    'DW_AT_low_pc' in d.attributes and 'DW_AT_abstract_origin' in d.attributes):
                origin = d.get_DIE_from_attribute('DW_AT_abstract_origin')
                if 'DW_AT_name' in origin.attributes:
                    functions.setdefault((unit, origin.attributes['DW_AT_name'].value.decode()), set()).add(
                        int(d.attributes['DW_AT_low_pc'].value))
            if 'DW_AT_name' not in d.attributes:
                continue
            n = d.attributes['DW_AT_name'].value.decode()
            if d.tag == 'DW_TAG_subprogram' and 'DW_AT_low_pc' in d.attributes:
                functions.setdefault((unit, n), set()).add(int(d.attributes['DW_AT_low_pc'].value))
            location = d.attributes.get('DW_AT_location')
            if d.tag == 'DW_TAG_variable' and location is not None and location.form == 'DW_FORM_exprloc':
                ops = expressions.parse_expr(location.value)
                if len(ops) == 1 and ops[0].op_name in ('DW_OP_addr', 'DW_OP_addrx'):
                    at = ops[0].args[0] if ops[0].op_name == 'DW_OP_addr' else dwarf.get_addr(cu, ops[0].args[0])
                    variables.setdefault((unit, n), set()).add(int(at))
            if d.tag == 'DW_TAG_enumerator':
                parsed['enums'][n] = d.attributes['DW_AT_const_value'].value
            if d.tag == 'DW_TAG_structure_type':
                fields = {c.attributes['DW_AT_name'].value.decode(): int(c.attributes['DW_AT_data_member_location'].value)
                          for c in d.iter_children() if c.tag == 'DW_TAG_member' and 'DW_AT_name' in c.attributes
                          and 'DW_AT_data_member_location' in c.attributes}
                if fields:
                    layout = (fields, d.attributes['DW_AT_byte_size'].value)
                    known = structures.setdefault(n, [])
                    if layout not in known:
                        known.append(layout)
    entry['image'] = parsed
    return parsed


class Image:
    """Loadable segments, symbols, functions and structure layouts of an ELF image.

    parts holds (address, bytes) for each PT_LOAD segment; symbols maps a symbol
    name to its addresses; functions maps a (compilation unit, name) pair to the
    addresses of DWARF subprograms and variables maps it to the addresses of
    statically allocated DWARF variables; enums maps an enumerator name to its value (the last one in DWARF order when
    units define the same name); layouts maps a structure name to its member
    offsets, and sizes maps those names to their byte sizes. layout_names selects the structures a fixture consumes, because
    unrelated compilation units may declare different private structures with
    the same name; any other repeated name must have one layout.
    """

    def __init__(self, path, layout_names=None):
        parsed = _parse(path)
        self.segments = list(parsed['segments'])
        self.parts = [(address, data) for address, _, data in self.segments]
        self.symbols = dict(parsed['symbols'])
        self.functions = dict(parsed['functions'])
        self.variables = dict(parsed['variables'])
        self.read_only = set(parsed['read_only'])
        self.enums = dict(parsed['enums'])
        self.layouts, self.sizes = {}, {}
        for n, known in parsed['structures'].items():
            if layout_names is None or n in layout_names:
                assert all(layout == known[0] for layout in known), n
                self.layouts[n], self.sizes[n] = dict(known[0][0]), known[0][1]

    def address(self, n, unit=None):
        """The one nonzero address of symbol n, or of function or static variable n in the unit whose name ends with unit."""
        values = self.symbols.get(n, set()) - {0}
        if len(values) > 1 and not unit:
            # Several objects share a short name (the read-only board description beside the writable board application
            # state): when exactly one is writable, the name means that one, which is what the checks poke.
            writable = {v for v in values if (n, v) not in self.read_only}
            if len(writable) == 1:
                values = writable
        if unit:
            values = set().union(*(v for table in (self.functions, self.variables)
                                   for (u, name), v in table.items() if name == n and u.endswith(unit)))
        assert len(values) == 1, (n, unit, values)
        return next(iter(values))


def flat_members(type_die):
    """Member offsets of a DWARF structure type, with the members of every nested structure member, at any depth, at
    their offset in the outer one. Each member is listed under its dotted path: 'result' at the top level,
    'domain.rail' for a service's struct os_owner_domain."""
    paths = {}

    def walk(die, base, prefix):
        for c in die.iter_children():
            if c.tag != 'DW_TAG_member' or 'DW_AT_name' not in c.attributes:
                continue
            name, at = c.attributes['DW_AT_name'].value.decode(), base + int(c.attributes['DW_AT_data_member_location'].value)
            paths[prefix + name] = at
            t = c.get_DIE_from_attribute('DW_AT_type') if 'DW_AT_type' in c.attributes else None
            while t is not None and t.tag in ('DW_TAG_typedef', 'DW_TAG_const_type', 'DW_TAG_volatile_type',
                                              'DW_TAG_atomic_type'):
                t = t.get_DIE_from_attribute('DW_AT_type') if 'DW_AT_type' in t.attributes else None
            if t is not None and t.tag == 'DW_TAG_structure_type':
                walk(t, at, prefix + name + '.')

    walk(type_die, 0, '')
    return paths

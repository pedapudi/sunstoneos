#!/usr/bin/env python3
"""Machine-readable board evidence records for the subsystem status files.

One JSON Lines file per subsystem lives in docs/evidence/. See docs/evidence.md.

  evidence.py add ENTRY_ID --subsystem S --measure name=value[unit] ...
  evidence.py validate             check schema, queue agreement and status claims
  evidence.py sync [--check]       rewrite (or compare) the table in each status file
  evidence.py table S              print the table for one subsystem
  evidence.py merge-driver ...     merge a status file for Git
"""
import argparse
import datetime
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
EVIDENCE = 'docs/evidence'
SCHEMA = ROOT / EVIDENCE / 'schema.json'
DEFAULT_QUEUE = Path('~/.cache/sunstoneos/board-queue').expanduser()
ENTRY = re.compile(r'\b\d{19}-[0-9a-f]{8}\b')
BEGIN, END = '<!-- evidence-table:begin -->', '<!-- evidence-table:end -->'
TABLE_SLOT = f'{BEGIN}\n{END}'
TABLE_HEADER = ('| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |\n'
                '| --- | --- | --- | --- | --- | --- | --- |')
ROW_KEY = re.compile(r'^\| `([^`]+)` \| ([^|]*) \| ')
FIELD_ORDER = ('id', 'subsystem', 'date', 'entry_id', 'port', 'image_sha256', 'git_revision',
               'design', 'image', 'hypothesis', 'prediction', 'reference', 'outcome', 'verdict', 'measurements', 'conditions', 'conclusion', 'narrative', 'evidence', 'note')


def load_schema():
    return json.loads(SCHEMA.read_text())


def check_value(value, schema, where, problems):
    """Validate the JSON Schema subset the record schema uses."""
    kinds = schema.get('type')
    if kinds is not None:
        kinds = kinds if isinstance(kinds, list) else [kinds]
        tests = {'string': lambda v: isinstance(v, str),
                 'number': lambda v: isinstance(v, (int, float)) and not isinstance(v, bool),
                 'object': lambda v: isinstance(v, dict), 'array': lambda v: isinstance(v, list),
                 'null': lambda v: v is None}
        if not any(tests[kind](value) for kind in kinds):
            problems.append(f'{where}: expected {"/".join(kinds)}')
            return
    if value is None:
        return
    if 'enum' in schema and value not in schema['enum']:
        problems.append(f'{where}: {value!r} is not one of {schema["enum"]}')
    if 'pattern' in schema and isinstance(value, str) and not re.fullmatch(schema['pattern'], value):
        problems.append(f'{where}: {value!r} does not match {schema["pattern"]}')
    if 'minLength' in schema and isinstance(value, str) and len(value) < schema['minLength']:
        problems.append(f'{where}: empty')
    if isinstance(value, dict):
        for name in schema.get('required', ()):
            if name not in value:
                problems.append(f'{where}: missing {name}')
        properties = schema.get('properties', {})
        for name, item in value.items():
            if name in properties:
                check_value(item, properties[name], f'{where}.{name}', problems)
            elif 'additionalProperties' in schema and isinstance(schema['additionalProperties'], dict):
                check_value(item, schema['additionalProperties'], f'{where}.{name}', problems)
            elif schema.get('additionalProperties') is False:
                problems.append(f'{where}: unknown field {name}')
    if isinstance(value, list) and 'items' in schema:
        for index, item in enumerate(value):
            check_value(item, schema['items'], f'{where}[{index}]', problems)


def read_records(path):
    records, problems = [], []
    for number, line in enumerate(Path(path).read_text().splitlines(), 1):
        if not line.strip():
            continue
        try:
            records.append((number, json.loads(line)))
        except ValueError as error:
            problems.append(f'{path}:{number}: invalid JSON ({error})')
    return records, problems


def evidence_files(root):
    return sorted((Path(root) / EVIDENCE).glob('*.jsonl'))


def validate_records(root, queue=None):
    """Return problems in every record file: schema, uniqueness, queue agreement."""
    schema = load_schema()
    problems, seen = [], {}
    for path in evidence_files(root):
        records, bad = read_records(path)
        problems += bad
        for number, record in records:
            where = f'{path.name}:{number}'
            check_value(record, schema, where, problems)
            if not isinstance(record, dict):
                continue
            if record.get('subsystem') != path.stem:
                problems.append(f'{where}: subsystem {record.get("subsystem")!r} is not {path.stem!r}')
            if record.get('id') in seen:
                problems.append(f'{where}: duplicate id {record.get("id")} (also {seen[record["id"]]})')
            seen[record.get('id')] = where
            problems += extension_problems(root, where, record)
            problems += address_problems(record, where)
            if record.get('entry_id'):
                for need in ('port', 'image_sha256', 'git_revision'):
                    if not record.get(need):
                        problems.append(f'{where}: a queue record requires {need}')
                if queue and (Path(queue) / 'entries' / record['entry_id'] / 'run/result.json').exists():
                    problems += queue_disagreements(record, Path(queue), where)
    return problems


REFERENCE = re.compile(r'(docs/[^#\s]+\.(?:md|jsonl))(?:#(\S+))?')
# Records are committed and published; scan and association results stay in the board queue on this machine. A record
# therefore holds no device address (an access point's BSSID locates the network) and no frequency and RSSI of one access
# point, which pick out the access point that the user's credential matched in the queue's scan list.
MAC = re.compile(r'(?<![0-9A-Fa-f])(?:[0-9A-Fa-f]{2}([:-])(?:[0-9A-Fa-f]{2}\1){4}[0-9A-Fa-f]{2}'
                 r'|[0-9A-Fa-f]{4}\.[0-9A-Fa-f]{4}\.[0-9A-Fa-f]{4})(?![0-9A-Fa-f])')
# A Wi-Fi record also holds no IPv4 address: a leased address, gateway or DNS server locates the network as a BSSID does.
# A dotted quad has exactly four parts of 0 to 255 and is not part of a longer dotted run, so a three-part version
# string or a five-part number passes. Radio records only (docs/evidence/radio.jsonl).
IPV4_OCTET = r'(?:25[0-5]|2[0-4]\d|[01]?\d?\d)'
IPV4 = re.compile(r'(?<![\d.])' + IPV4_OCTET + r'(?:\.' + IPV4_OCTET + r'){3}(?!\.?\d)')
IPV4_SUBSYSTEMS = ('radio',)
# Protocol constants that have the address format and name no device.
PROTOCOL_ADDRESSES = {
    '00:00:00:00:00:00': 'unset address',
    'ff:ff:ff:ff:ff:ff': 'broadcast address',
    '01:80:c2:00:00:03': 'IEEE 802.1X PAE group address, the EAPOL destination',
    'aa:aa:03:00:00:00': 'LLC/SNAP header: DSAP, SSAP, control and a zero OUI',
}
# A range such as "2412 to 2462 MHz" or "between -95 and -20 dBm" counts both of its ends.
RANGE = r'(?:\s*(?:to|and|-|\u2013)\s*({number}))?'
DBM = re.compile(r'(?<![\d.])(-?\d+(?:\.\d+)?)' + RANGE.format(number=r'-?\d+(?:\.\d+)?') + r'\s*dBm\b')
MHZ = re.compile(r'(?<![\d.])(\d{4})(?:\.0+)?' + RANGE.format(number=r'\d{4}') + r'\s*MHz\b')


def figures(pattern, text):
    return [value for match in pattern.findall(text) for value in match if value]


def wifi_channel(mhz):
    """Whether a frequency in MHz is a 2.4, 5 or 6 GHz Wi-Fi channel centre (IEEE 802.11 channel numbering)."""
    if mhz != int(mhz):
        return False
    mhz = int(mhz)
    return (2412 <= mhz <= 2472 and mhz % 5 == 2) or mhz == 2484 or \
        (5160 <= mhz <= 5885 and mhz % 5 == 0) or (5935 <= mhz <= 7115 and mhz % 5 == 0)


def strings(value):
    if isinstance(value, str):
        yield value
    elif isinstance(value, dict):
        for key, item in value.items():
            yield str(key)
            yield from strings(item)
    elif isinstance(value, list):
        for item in value:
            yield from strings(item)


def address_problems(record, where):
    """A MAC-format value other than a protocol constant, a BSSID field, one access point's frequency and RSSI, or in
    a radio record an IPv4 address."""
    problems = []
    ipv4 = record.get('subsystem') in IPV4_SUBSYSTEMS
    for text in strings(record):
        if ipv4 and IPV4.search(text):
            problems.append(f'{where}: holds an IPv4 address; Wi-Fi records carry no leased, gateway or server address')
        for match in MAC.finditer(text):
            digits = re.sub(r'[^0-9a-f]', '', match.group(0).lower())
            if ':'.join(digits[i:i + 2] for i in range(0, 12, 2)) not in PROTOCOL_ADDRESSES:
                problems.append(f'{where}: holds a device address; records carry no BSSID or MAC address')
        for sentence in re.split(r'(?<=[.;])\s+', text):
            channels = [m for m in figures(MHZ, sentence) if wifi_channel(int(m))]
            if len(channels) == 1 and len(figures(DBM, sentence)) == 1:
                problems.append(f'{where}: pairs one channel frequency with one RSSI, which identifies an access point')
    measures = record.get('measurements') or []
    names = [str(item.get('name', '')).lower() for item in measures if isinstance(item, dict)]
    if any('bssid' in name for name in names) or any('bssid' in str(key).lower() for key in record.get('conditions') or {}):
        problems.append(f'{where}: a measurement or condition names a BSSID')
    signal = any(isinstance(item, dict) and (item.get('unit') == 'dBm' or 'rssi' in str(item.get('name', '')).lower())
                 for item in measures)
    frequency = any(isinstance(item, dict) and item.get('unit') == 'MHz' and isinstance(item.get('value'), (int, float))
                    and wifi_channel(item['value']) for item in measures)
    frequency |= any(wifi_channel(int(m)) for value in (record.get('conditions') or {}).values()
                     for m in figures(MHZ, str(value)))
    if signal and frequency:
        problems.append(f'{where}: measures an RSSI beside a channel frequency, which identifies an access point')
    return sorted(set(problems))


def heading_anchors(path):
    """The anchors of a Markdown file: GitHub heading slugs and explicit <a id> tags."""
    text = Path(path).read_text()
    found = set(re.findall(r'<a id="([^"]+)"', text))
    for heading in re.findall(r'^#{1,6}\s+(.+?)\s*$', text, re.M):
        slug = re.sub(r'[^\w\s-]', '', re.sub(r'[`*]', '', heading).lower()).strip().replace(' ', '-')
        found.add(slug)
    return found


def reference_problems(root, where, record):
    """A reference of the form docs/PATH.md#ANCHOR (or PATH.jsonl#ID) must resolve."""
    match = REFERENCE.fullmatch(record.get('reference') or '')
    if not match:
        return []
    path, anchor = match.groups()
    target = Path(root) / path
    if not target.exists():
        return [f'{where}: reference {path} does not exist']
    if not anchor:
        return []
    if path.endswith('.jsonl'):
        known = {item.get('id') for _, item in read_records(target)[0]}
    else:
        known = heading_anchors(target)
    return [] if anchor in known else [f'{where}: reference anchor #{anchor} not found in {path}']


def extension_problems(root, where, record):
    """Rules for the prediction, conclusion and narrative fields."""
    problems = reference_problems(root, where, record)
    if record.get('prediction') and not record.get('conclusion'):
        problems.append(f'{where}: a record with a prediction requires a conclusion')
    if not record.get('entry_id') and not record.get('measurements') and not record.get('narrative'):
        problems.append(f'{where}: a record without a queue entry needs measurements or a narrative')
    design = record.get('design')
    if design and not (Path(root) / design.split('#')[0]).exists():
        problems.append(f'{where}: design {design} does not exist')
    return problems


def queue_disagreements(record, queue, where):
    result = json.loads((queue / 'entries' / record['entry_id'] / 'run/result.json').read_text())
    problems = []
    for mine, theirs in (('image_sha256', 'image_sha256'), ('git_revision', 'git_revision'),
                         ('port', 'port'), ('outcome', 'outcome')):
        if result.get(theirs) is not None and record.get(mine) != result[theirs]:
            problems.append(f'{where}: {mine} {record.get(mine)!r} differs from result.json {result[theirs]!r}')
    return problems


def split_value(text):
    match = re.fullmatch(r'\s*(-?\d+(?:\.\d+)?(?:[eE][-+]?\d+)?)\s*(.*?)\s*', text)
    if not match:
        raise SystemExit(f'Measurement value {text!r} must be a number followed by an optional unit.')
    number = float(match.group(1))
    return (int(number) if number.is_integer() and '.' not in match.group(1) and 'e' not in match.group(1).lower()
            else number), match.group(2)


def parse_measure(text):
    name, separator, value = text.partition('=')
    if not separator or not re.fullmatch(r'[a-z][a-z0-9_]*', name):
        raise SystemExit(f'Measurement {text!r} must read name=value[unit] with a lowercase snake_case name.')
    number, unit = split_value(value)
    return {'name': name, 'value': number, 'unit': unit}


def default_verdict(outcome, result):
    if outcome == 'returned':
        passed = result.get('normal_return') is not False
    elif outcome == 'left-running':
        boot = result.get('boot_once') or {}
        console = boot.get('usb0_run') or {}
        passed = (boot.get('passed') is True and console.get('passed') is True and
                  not result.get('first_failure') and not result.get('quarantined'))
    elif outcome in ('refused-before-launch', 'upload-fault'):
        return 'inconclusive'
    else:
        return 'failed'
    if not passed or result.get('decoder_failures'):
        return 'failed'
    return 'inconclusive' if result.get('decode_error') else 'passed'


def queue_record(queue, entry_id, subsystem):
    directory = Path(queue) / 'entries' / entry_id
    entry = json.loads((directory / 'entry.json').read_text())
    result_path = directory / 'run/result.json'
    result = json.loads(result_path.read_text()) if result_path.exists() else {}
    stamp = result.get('time') or entry.get('submitted')
    outcome = result.get('outcome', 'not-run')
    reference = entry.get('reference')
    if isinstance(reference, dict):
        reference = f"none: {reference['reason']}" if reference.get('none') else f"{reference['path']}#{reference['anchor']}"
    conditions = {'kind': entry.get('kind')} if entry.get('kind') else {}
    if result.get('dram_mode'):
        conditions['dram_mode'] = result['dram_mode']
    measurements = []
    total = (result.get('durations') or {}).get('total')
    if isinstance(total, (int, float)):
        measurements.append({'name': 'run_total', 'value': round(total, 3), 'unit': 's'})
    return {'id': entry_id, 'subsystem': subsystem,
            'date': datetime.datetime.fromtimestamp(stamp, datetime.timezone.utc).strftime('%Y-%m-%d') if stamp else None,
            'entry_id': entry_id, 'port': result.get('port') or entry.get('port'),
            'image_sha256': result.get('image_sha256') or entry.get('image_sha256'),
            'git_revision': result.get('git_revision'),
            'hypothesis': entry.get('hypothesis') or '', 'outcome': outcome,
            **({'reference': reference} if reference else {}),
            'verdict': default_verdict(outcome, result), 'measurements': measurements,
            'conditions': conditions,
            'evidence': [str(directory / 'run').replace(str(Path.home()), '~')], 'note': ''}


def ordered(record):
    return {key: record[key] for key in FIELD_ORDER if key in record}


def append_record(root, record, replace=False):
    refused = address_problems(record, f'record {record.get("id")}')
    if refused:
        raise SystemExit('\n'.join(refused))
    path = Path(root) / EVIDENCE / f'{record["subsystem"]}.jsonl'
    path.parent.mkdir(parents=True, exist_ok=True)
    records, _ = read_records(path) if path.exists() else ([], [])
    existing = [item for _, item in records]
    if any(item.get('id') == record['id'] for item in existing):
        if not replace:
            raise SystemExit(f'Record {record["id"]} already exists in {path.name}; pass --replace to overwrite it.')
        existing = [item for item in existing if item.get('id') != record['id']]
    existing.append(ordered(record))
    path.write_text(''.join(json.dumps(item, ensure_ascii=False) + '\n' for item in existing))
    return path


def cmd_add(args):
    root = Path(args.root)
    record = queue_record(args.queue, args.entry_id, args.subsystem)
    if args.hypothesis:
        record['hypothesis'] = args.hypothesis
    if args.verdict:
        record['verdict'] = args.verdict
    if args.note:
        record['note'] = args.note
    for field in ('prediction', 'conclusion', 'design'):
        if getattr(args, field):
            record[field] = getattr(args, field)
    if args.date:
        record['date'] = args.date
    for measurement in (parse_measure(item) for item in args.measure):
        if any(item['name'] == measurement['name'] for item in record['measurements']):
            raise SystemExit(f'Measurement {measurement["name"]} is already in the record: add fills run_total from '
                             'result.json, and each name appears once.')
        record['measurements'].append(measurement)
    for item in args.condition:
        name, separator, value = item.partition('=')
        if not separator:
            raise SystemExit(f'Condition {item!r} must read name=value.')
        record['conditions'][name] = value
    record['evidence'] += [path for path in dict.fromkeys(args.evidence) if path not in record['evidence']]
    problems = []
    check_value(record, load_schema(), 'record', problems)
    if problems:
        raise SystemExit('\n'.join(problems))
    print(append_record(root, record, args.replace))


def load_all(root):
    result = {}
    for path in evidence_files(root):
        records, _ = read_records(path)
        result[path.stem] = [record for _, record in records]
    return result


def measurement_text(record):
    return ', '.join(f'{item["name"]} {item["value"]:g}{" " + item["unit"] if item["unit"] else ""}'
                     for item in record.get('measurements', []))


def record_rows(records):
    rows = []
    for record in records:
        date, record_id = record.get('date') or '', record['id']
        image = (record.get('image_sha256') or '')[:12]
        line = (f'| `{record_id}` | {date} | {record.get("port") or ""} | '
                f'`{image}` | {record["outcome"]} | {record["verdict"]} | {measurement_text(record)} |')
        rows.append((date, record_id, line))
    return rows


def render_table(rows):
    return '\n'.join([TABLE_HEADER, *(line for _, _, line in sorted(rows))])


def table(records):
    return render_table(record_rows(records))


def render_rows(subsystem, rows):
    if not rows:
        return f'{BEGIN}\nNo board result is recorded in `docs/evidence/{subsystem}.jsonl`.\n{END}'
    return (f'{BEGIN}\n{len(rows)} records in `docs/evidence/{subsystem}.jsonl`; '
            f'run `tools/evidence.py sync` to regenerate this table.\n\n{render_table(rows)}\n{END}')


def render_block(subsystem, records):
    return render_rows(subsystem, record_rows(records))


def sync_file(path, records):
    """Return the status text with a current table, or None when the file has no table marker."""
    text = path.read_text()
    if BEGIN not in text or END not in text:
        return None
    head, rest = text.split(BEGIN, 1)
    return head + render_block(path.stem, records) + rest.split(END, 1)[1]


def cmd_sync(args):
    root, stale = Path(args.root), []
    everything = load_all(root)
    for path in sorted((root / 'docs/status').glob('*.md')):
        updated = sync_file(path, everything.get(path.stem, []))
        if updated is not None and updated != path.read_text():
            stale.append(str(path.relative_to(root)))
            if not args.check:
                path.write_text(updated)
    if args.check and stale:
        raise SystemExit('Evidence table out of date in: ' + ', '.join(stale))
    print('stale: ' + ', '.join(stale) if stale else 'tables current')


def claim_problems(root):
    """Every queue entry a status file cites must have a record."""
    root, problems = Path(root), []
    everything = load_all(root)
    known = {record['id'] for records in everything.values() for record in records}
    known |= {record.get('entry_id') for records in everything.values() for record in records}
    for path in sorted((root / 'docs/status').glob('*.md')):
        text = path.read_text()
        if BEGIN not in text:
            continue
        name = str(path.relative_to(root))
        updated = sync_file(path, everything.get(path.stem, []))
        if updated != text:
            problems.append(f'{name}: evidence table does not match docs/evidence/{path.stem}.jsonl')
        for entry in sorted(set(ENTRY.findall(text.split(BEGIN, 1)[0] + text.split(END, 1)[1]))):
            if entry not in known:
                problems.append(f'{name}: cites queue entry {entry} that has no evidence record')
    return problems


def cmd_validate(args):
    queue = Path(args.queue) if Path(args.queue).exists() else None
    problems = validate_records(args.root, queue) + claim_problems(args.root)
    for item in problems:
        print(item)
    if problems:
        raise SystemExit(1)
    count = sum(len(items) for items in load_all(args.root).values())
    print(f'{count} records valid')


def cmd_table(args):
    print(table(load_all(args.root).get(args.subsystem, [])))


def merge_input(path, subsystem):
    """Keep the table's position in the prose and index its rendered rows by record ID."""
    text = path.read_bytes().decode('utf-8')
    if BEGIN not in text and END not in text:
        return text, {}
    if text.count(BEGIN) != 1 or text.count(END) != 1:
        raise ValueError('expected one pair of evidence table markers')
    head, _, rest = text.partition(BEGIN)
    body, end, tail = rest.partition(END)
    rows = {}
    for line in body.splitlines():
        match = ROW_KEY.match(line)
        if match:
            record_id, date = match.groups()
            rows[record_id] = (date, record_id, line)
    if not end or BEGIN + body + END != render_rows(subsystem, rows.values()):
        raise ValueError('expected a generated evidence table')
    return head + TABLE_SLOT + tail, rows


def merge_rows(base, current, other):
    """Union independent additions and carry one-sided edits or deletions through."""
    rows = []
    for record_id in base.keys() | current.keys() | other.keys():
        before, ours, theirs = base.get(record_id), current.get(record_id), other.get(record_id)
        if ours == before:
            row = theirs
        elif theirs == before or ours == theirs:
            row = ours
        else:
            raise ValueError(f'competing evidence rows for {record_id}')
        if row is not None:
            rows.append(row)
    return rows


def cmd_merge_driver(args):
    base, current, other = map(Path, (args.base, args.current, args.other))
    subsystem = Path(args.path).stem
    command = ['git', 'merge-file', '--stdout', '--marker-size', str(args.marker_size),
               '-L', args.current_label, '-L', args.base_label, '-L', args.other_label, '--']
    problem = None
    try:
        (base_text, base_rows), (ours_text, ours_rows), (other_text, other_rows) = [
            merge_input(path, subsystem) for path in (base, current, other)]
        rows = merge_rows(base_rows, ours_rows, other_rows)
    except ValueError as error:
        # Give Git the original contents when the generated block cannot be interpreted.
        problem = error
        result = subprocess.run([*command, current, base, other], stdout=subprocess.PIPE)
        merged = result.stdout
    else:
        with tempfile.TemporaryDirectory(prefix='evidence-merge-', dir=current.parent) as directory:
            paths = [Path(directory, name) for name in ('current', 'base', 'other')]
            for path, text in zip(paths, (ours_text, base_text, other_text)):
                path.write_bytes(text.encode('utf-8'))
            result = subprocess.run([*command, *paths], stdout=subprocess.PIPE)
        slot = TABLE_SLOT.encode('utf-8')
        count = result.stdout.count(slot)
        if count > 1 or (count == 0 and rows):
            problem = 'could not place one generated evidence table'
        merged = result.stdout.replace(slot, render_rows(subsystem, rows).encode('utf-8'))

    if 0 <= result.returncode <= 127:
        current.write_bytes(merged)
    if problem:
        print(f'{args.path}: {problem}', file=sys.stderr)
    raise SystemExit(result.returncode or bool(problem))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--root', default=str(ROOT))
    parser.add_argument('--queue', default=str(DEFAULT_QUEUE))
    commands = parser.add_subparsers(dest='command', required=True)
    add = commands.add_parser('add', help='record a queue result')
    add.add_argument('entry_id')
    add.add_argument('--subsystem', required=True)
    add.add_argument('--measure', action='append', default=[], metavar='NAME=VALUE[UNIT]')
    add.add_argument('--condition', action='append', default=[], metavar='NAME=VALUE')
    add.add_argument('--evidence', action='append', default=[], metavar='PATH')
    add.add_argument('--verdict', choices=('passed', 'failed', 'inconclusive'))
    add.add_argument('--hypothesis')
    add.add_argument('--note')
    add.add_argument('--prediction')
    add.add_argument('--conclusion')
    add.add_argument('--design')
    add.add_argument('--date')
    add.add_argument('--replace', action='store_true')
    add.set_defaults(run=cmd_add)
    validate = commands.add_parser('validate')
    validate.set_defaults(run=cmd_validate)
    sync = commands.add_parser('sync')
    sync.add_argument('--check', action='store_true')
    sync.set_defaults(run=cmd_sync)
    show = commands.add_parser('table')
    show.add_argument('subsystem')
    show.set_defaults(run=cmd_table)
    merge = commands.add_parser('merge-driver', help='merge status prose and generated rows for Git')
    for name in ('base', 'current', 'other'):
        merge.add_argument(name)
    merge.add_argument('marker_size', type=int)
    for name in ('path', 'base_label', 'current_label', 'other_label'):
        merge.add_argument(name)
    merge.set_defaults(run=cmd_merge_driver)
    args = parser.parse_args()
    args.run(args)


if __name__ == '__main__':
    main()

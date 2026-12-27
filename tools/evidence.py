#!/usr/bin/env python3
"""Machine-readable board evidence records for the subsystem status files.

One JSON Lines file per subsystem lives in docs/evidence/. See docs/evidence.md.

  evidence.py add ENTRY_ID --subsystem S --measure name=value[unit] ...
  evidence.py validate             check schema, queue agreement and status claims
  evidence.py table S              print the table for one subsystem
"""
import argparse
import datetime
import json
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
EVIDENCE = 'docs/evidence'
SCHEMA = ROOT / EVIDENCE / 'schema.json'
DEFAULT_QUEUE = Path('~/.cache/sunstoneos/board-queue').expanduser()
ENTRY = re.compile(r'\b\d{19}-[0-9a-f]{8}\b')
BEFORE_LAUNCH = ('refused-before-launch', 'upload-fault')
# Sites where the queue supplies a host error because the runner left no result.
MISSING_RESULT_SITES = ('daemon-interrupted', 'host-stop', 'runner-process')
TABLE_HEADER = ('| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |\n'
                '| --- | --- | --- | --- | --- | --- | --- |')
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
            if record.get('entry_id') and queue:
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
    """Record constraints beyond the schema, shared by add and validate."""
    problems = reference_problems(root, where, record)
    if record.get('entry_id'):
        conditions = record.get('conditions') or {}
        unassigned = (record.get('outcome') == 'refused-before-launch' and record.get('port') is None
                      and conditions.get('requested_port'))
        missing_result = (record.get('outcome') == 'host-error'
                          and conditions.get('host_failure_site') in MISSING_RESULT_SITES)
        required = ['image_sha256'] if unassigned else ['port', 'image_sha256']
        if unassigned or missing_result:
            if record.get('git_revision') is not None or record.get('verdict') == 'passed':
                problems.append(f'{where}: no runner result to establish an image revision or passing verdict')
        else:
            required.append('git_revision')
        for need in required:
            if not record.get(need):
                problems.append(f'{where}: a queue record requires {need}')
    if record.get('outcome') in BEFORE_LAUNCH and record.get('verdict') != 'inconclusive':
        problems.append(f'{where}: {record["outcome"]} leaves the application claim inconclusive')
    if record.get('prediction') and not record.get('conclusion'):
        problems.append(f'{where}: a record with a prediction requires a conclusion')
    if not record.get('entry_id') and not record.get('measurements') and not record.get('narrative'):
        problems.append(f'{where}: a record without a queue entry needs measurements or a narrative')
    design = record.get('design')
    if design and not (Path(root) / design.split('#')[0]).exists():
        problems.append(f'{where}: design {design} does not exist')
    return problems


def queue_result(directory, entry=None):
    path = directory / 'run/result.json'
    if path.exists():
        return json.loads(path.read_text()), path
    # The runner also archives the result in entry.json. Older runs may have only this copy.
    archive = directory / 'entry.json'
    if entry is None and archive.exists():
        entry = json.loads(archive.read_text())
    if entry and entry.get('state') == 'done' and entry.get('result'):
        return entry['result'], archive
    return {}, path


def queue_refusal(result):
    """The queue refused the job before assigning a board or reading the image revision."""
    return (result.get('outcome') == 'refused-before-launch' and result.get('launch_attempted') is False
            and (result.get('first_failure') or {}).get('site') == 'queue')


def host_failure_site(result):
    site = (result.get('first_failure') or {}).get('site')
    if result.get('outcome') == 'host-error' and result.get('git_revision') is None and site in MISSING_RESULT_SITES:
        return site


def queue_disagreements(record, queue, where):
    result, source = queue_result(queue / 'entries' / record['entry_id'])
    problems = []
    conditions = record.get('conditions') or {}
    if result and 'host_failure_site' in conditions and conditions['host_failure_site'] != host_failure_site(result):
        problems.append(f'{where}: host_failure_site differs from {source.name}')
    if queue_refusal(result):
        if record.get('port') is not None or record.get('git_revision') is not None:
            problems.append(f'{where}: the queue refused this job before assigning a board or reading the image revision')
        record = dict(record, port=conditions.get('requested_port'))
    for key in ('image_sha256', 'git_revision', 'port', 'outcome'):
        if result.get(key) is not None and record.get(key) != result[key]:
            problems.append(f'{where}: {key} {record.get(key)!r} differs from {source.name} {result[key]!r}')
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
        if result.get('normal_return') is False:
            return 'failed'
        # A decoder can unpack fields without checking them, even with an empty failures list.
        decoded = result.get('decoded')
        passed = decoded.get('passed') if isinstance(decoded, dict) else None
    elif outcome == 'left-running':
        boot = result.get('boot_once') or {}
        console = boot.get('usb0_run') or {}
        passed = boot.get('passed') is True and console.get('passed') is True
    elif outcome in BEFORE_LAUNCH or outcome == 'not-run':
        return 'inconclusive'
    else:
        return 'failed'
    if passed is False or result.get('decoder_failures') or result.get('first_failure') or result.get('quarantined'):
        return 'failed'
    return 'passed' if passed is True and not result.get('decode_error') else 'inconclusive'


def queue_record(queue, entry_id, subsystem):
    directory = Path(queue) / 'entries' / entry_id
    entry = json.loads((directory / 'entry.json').read_text())
    result, source = queue_result(directory, entry)
    evidence = source.parent if source.name == 'result.json' else source
    stamp = result.get('time') or entry.get('submitted')
    outcome = result.get('outcome', 'not-run')
    reference = entry.get('reference')
    if isinstance(reference, dict):
        reference = f"none: {reference['reason']}" if reference.get('none') else f"{reference['path']}#{reference['anchor']}"
    conditions = {'kind': entry.get('kind')} if entry.get('kind') else {}
    port = result.get('port') or entry.get('port')
    if queue_refusal(result):
        conditions['requested_port'] = port
        port = None
    if site := host_failure_site(result):
        conditions['host_failure_site'] = site
    if result.get('git_revision') is None and entry.get('session_revision'):
        conditions['session_revision'] = entry['session_revision']
    if result.get('dram_mode'):
        conditions['dram_mode'] = result['dram_mode']
    measurements = []
    total = (result.get('durations') or {}).get('total')
    if isinstance(total, (int, float)):
        measurements.append({'name': 'run_total', 'value': round(total, 3), 'unit': 's'})
    return {'id': entry_id, 'subsystem': subsystem,
            'date': datetime.datetime.fromtimestamp(stamp, datetime.timezone.utc).strftime('%Y-%m-%d') if stamp else None,
            'entry_id': entry_id, 'port': port,
            'image_sha256': result.get('image_sha256') or entry.get('image_sha256'),
            'git_revision': result.get('git_revision'),
            'hypothesis': entry.get('hypothesis') or '', 'outcome': outcome,
            **({'reference': reference} if reference else {}),
            'verdict': default_verdict(outcome, result), 'measurements': measurements,
            'conditions': conditions,
            'evidence': [str(evidence).replace(str(Path.home()), '~')], 'note': ''}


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
    if args.verdict and args.verdict != record['verdict']:
        if args.verdict != 'inconclusive' and not (args.measure or (args.conclusion or '').strip()):
            raise SystemExit('Support the verdict with --measure or describe the observation in --conclusion.')
        record['verdict'] = args.verdict
    if args.note:
        record['note'] = args.note
    for field in ('conclusion', 'design'):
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
        if name == 'host_failure_site' or (name in ('requested_port', 'session_revision') and name in record['conditions']):
            raise SystemExit(f'Condition {name} comes from the queue.')
        record['conditions'][name] = value
    record['evidence'] += [path for path in dict.fromkeys(args.evidence) if path not in record['evidence']]
    problems = extension_problems(root, 'record', record)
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


def table(records):
    lines = [TABLE_HEADER]
    for record in sorted(records, key=lambda r: (r.get('date') or '', r['id'])):
        image = (record.get('image_sha256') or '')[:12]
        lines.append(f'| `{record["id"]}` | {record.get("date") or ""} | {record.get("port") or ""} | '
                     f'`{image}` | {record["outcome"]} | {record["verdict"]} | {measurement_text(record)} |')
    return '\n'.join(lines)


def claim_problems(root):
    """Every queue entry a status file cites must have a record."""
    root, problems = Path(root), []
    everything = load_all(root)
    known = {record['id'] for records in everything.values() for record in records}
    known |= {record.get('entry_id') for records in everything.values() for record in records}
    for path in sorted((root / 'docs/status').glob('*.md')):
        name = str(path.relative_to(root))
        for entry in sorted(set(ENTRY.findall(path.read_text()))):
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


def main(argv=None):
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
    add.add_argument('--verdict', choices=('passed', 'failed', 'inconclusive'),
                     help='Assess the queued prediction using --measure or a qualitative --conclusion.')
    add.add_argument('--note')
    add.add_argument('--conclusion')
    add.add_argument('--design')
    add.add_argument('--date')
    add.add_argument('--replace', action='store_true')
    add.set_defaults(run=cmd_add)
    validate = commands.add_parser('validate')
    validate.set_defaults(run=cmd_validate)
    show = commands.add_parser('table')
    show.add_argument('subsystem')
    show.set_defaults(run=cmd_table)
    args = parser.parse_args(argv)
    args.run(args)


if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""Check tools/evidence.py: the committed records and status claims are valid, and malformed records and unrecorded citations are refused."""
import argparse
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('evidence', ROOT / 'tools/evidence.py')
evidence = importlib.util.module_from_spec(spec)
spec.loader.exec_module(evidence)


class Check(unittest.TestCase):
    output_root = None

    def setUp(self):
        if self.output_root is None:
            raise RuntimeError('The fixture requires a new --output directory.')
        self.root = Path(tempfile.mkdtemp(prefix='evidence-', dir=self.output_root))
        (self.root / 'docs').mkdir()
        (self.root / 'docs/status').mkdir()

    def test_queue_verdict(self):
        def verdict(outcome, **fields):
            return evidence.default_verdict(outcome, fields)

        boot = {'passed': True}
        self.assertEqual(verdict('left-running', boot_once=boot), 'failed')
        boot['usb0_run'] = {'passed': False}
        self.assertEqual(verdict('left-running', boot_once=boot), 'failed')
        boot['usb0_run']['passed'] = True
        self.assertEqual(verdict('left-running', boot_once=boot), 'passed')
        self.assertEqual(verdict('returned', decoded={'passed': True}), 'passed')
        self.assertEqual(verdict('returned', decoded={'passed': False}), 'failed')
        self.assertEqual(verdict('returned', decoded={'passed': True}, decoder_failures=['bad job']), 'failed')
        self.assertEqual(verdict('returned', decoded={'passed': True}, decode_error={'failures': 'invalid'}), 'inconclusive')
        self.assertEqual(verdict('returned', decoded={'stage': 1}, decoder_failures=[]), 'inconclusive')
        self.assertEqual(verdict('returned', normal_return=True), 'inconclusive')

    def test_add_queue_results(self):
        prediction = 'The adapter enumerates and echoes all 16 bytes.'
        result = dict(image_sha256='a' * 64, git_revision='b' * 40, port='3-1', durations={'total': 1})

        def submit(number, **fields):
            identifier = f'1793513595977482947-{number:08x}'
            run = self.root / 'entries' / identifier / 'run'
            run.mkdir(parents=True)
            (run.parent / 'entry.json').write_text(json.dumps(dict(hypothesis=prediction, session_revision='c' * 40)))
            (run / 'result.json').write_text(json.dumps(dict(result, **fields)))
            return ['--queue', str(self.root), '--root', str(self.root), 'add', identifier, '--subsystem', 'usb']

        upload = submit(1, outcome='upload-fault', launch_attempted=False)
        evidence.main(upload)
        with self.assertRaisesRegex(SystemExit, 'inconclusive'):
            evidence.main(upload + ['--replace', '--verdict', 'passed', '--measure', 'bytes=16'])
        refused = submit(2, outcome='refused-before-launch', port='any', git_revision=None,
                         launch_attempted=False, first_failure={'site': 'queue'})
        evidence.main(refused)
        returned = submit(3, outcome='returned', normal_return=True)
        with self.assertRaisesRegex(SystemExit, '--measure'):
            evidence.main(returned + ['--verdict', 'passed'])
        evidence.main(returned + ['--verdict', 'passed', '--measure', 'echo_bytes=16'])
        uncertain = submit(4, outcome='refused-before-launch', git_revision=None, first_failure={'site': 'queue'})
        with self.assertRaisesRegex(SystemExit, 'git_revision'):
            evidence.main(uncertain)
        interrupted = submit(5, outcome='host-error', git_revision=None, first_failure={'site': 'runner-process'})
        evidence.main(interrupted)
        self.assertEqual(evidence.validate_records(self.root, self.root), [])
        fault, refusal, checked, host = evidence.load_all(self.root)['usb']
        self.assertEqual((fault['outcome'], fault['verdict']), ('upload-fault', 'inconclusive'))
        self.assertEqual(refusal['verdict'], 'inconclusive')
        self.assertIsNone(refusal['port'])
        self.assertIsNone(refusal['git_revision'])
        self.assertEqual(refusal['conditions'], dict(requested_port='any', session_revision='c' * 40))
        self.assertEqual(checked['hypothesis'], prediction)
        self.assertNotIn('prediction', checked)
        self.assertEqual(checked['verdict'], 'passed')
        self.assertEqual((host['image_sha256'], host['port'], host['git_revision']), ('a' * 64, '3-1', None))
        self.assertEqual(host['conditions'], dict(host_failure_site='runner-process', session_revision='c' * 40))
        host['conditions']['host_failure_site'] = 'host-stop'
        self.assertIn('host_failure_site', evidence.queue_disagreements(host, self.root, 'host')[0])

    def test_archived_result(self):
        entry = self.root / 'entries/fixture'
        entry.mkdir(parents=True)
        result = {'outcome': 'returned', 'normal_return': True, 'port': '3-1'}
        (entry / 'entry.json').write_text(json.dumps({'state': 'done', 'result': result}))
        record = evidence.queue_record(self.root, 'fixture', 'storage')
        self.assertEqual(record['verdict'], 'inconclusive')
        self.assertTrue(record['evidence'][0].endswith('/fixture/entry.json'))
        record['port'] = '3-3'
        self.assertIn('entry.json', evidence.queue_disagreements(record, self.root, 'fixture')[0])
        (entry / 'run').mkdir()
        (entry / 'run/result.json').write_text(json.dumps(dict(result, port='3-3')))
        self.assertEqual(evidence.queue_disagreements(record, self.root, 'fixture'), [])

    def test_evidence_records_and_claims(self):
        queue = evidence.DEFAULT_QUEUE if evidence.DEFAULT_QUEUE.exists() else None
        self.assertEqual(evidence.validate_records(ROOT, queue), [])
        self.assertEqual(evidence.claim_problems(ROOT), [])
        # The same checks reject malformed records and unrecorded citations.
        (self.root / 'docs/evidence').mkdir()
        (self.root / 'docs/evidence/schema.json').write_bytes((ROOT / 'docs/evidence/schema.json').read_bytes())
        good = {'id': 'fixture-1', 'subsystem': 'cpu', 'hypothesis': 'h', 'outcome': 'returned',
                'verdict': 'passed', 'measurements': [{'name': 'rtt_p50', 'value': 1.5, 'unit': 'us'}],
                'conditions': {}, 'evidence': ['x']}
        records = self.root / 'docs/evidence/cpu.jsonl'
        records.write_text(json.dumps(good) + '\n')
        self.assertEqual(evidence.validate_records(self.root), [])
        bad = dict(good, id='fixture-2', verdict='great', measurements=[{'name': 'Bad Name', 'value': 'x', 'unit': ''}])
        records.write_text(json.dumps(good) + '\n' + json.dumps(bad) + '\n' + json.dumps(good) + '\n')
        problems = evidence.validate_records(self.root)
        self.assertTrue(any('verdict' in item for item in problems), problems)
        self.assertTrue(any('measurements[0].name' in item for item in problems), problems)
        self.assertTrue(any('duplicate id' in item for item in problems), problems)
        status = self.root / 'docs/status/cpu.md'
        good['entry_id'] = '1793513595977482947-679bf1ea'
        records.write_text(json.dumps(good) + '\n')
        self.assertIn('| `fixture-1` |  |  | `` | returned | passed | rtt_p50 1.5 us |', evidence.table([good]))
        status.write_text(f"# CPU\n\nSee run {good['entry_id']}.\n")
        self.assertEqual(evidence.claim_problems(self.root), [])
        status.write_text('# CPU\n\nSee run 1793513595977482947-679bf1eb.\n')
        self.assertTrue(any('no evidence record' in item for item in evidence.claim_problems(self.root)))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True, help='new directory retaining all fixtures')
    arguments = parser.parse_args()
    arguments.output.mkdir(parents=True, exist_ok=False)
    Check.output_root = arguments.output
    unittest.main(argv=['evidence-records'])

"""Resume the native label dependency investigation with one command.

Purpose: follow new resolved native dependencies without hand-issued REA calls.
Invocation: python3 -B trace_native_label_requirements.py [--cached-only].
Contract: reuse the existing retained REA FIFO and analyze_function dossiers;
one RPC at a time, durable pending requests, no engine restart/close, no app edits.
Output: atomic state.json, report.json and requirements.md under mounted storage.
Every discovered call edge is retained. Standard-library/external boundaries,
indirect calls, missing bodies and incomplete value flow are explicit obligations.
A drained work queue proves traversal coverage, never exact runtime equivalence.
Verification: --cached-only exercises real saved dossiers without new analysis;
the default invocation resumes the same frontier against the retained engine.
"""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import select
import subprocess
import uuid


VOLUME = Path('/mnt/HC_Volume_105518598/agent-work')
SESSION = VOLUME / 'worktrees/iosmaps-token-free/.work/automation/rea-session'
EVIDENCE = SESSION / 'evidence'
OUTPUT = VOLUME / 'verification/native-label-density-20261203/automatic-trace'
TARGET_SHA = '306f85474974832f7fcae2c2593cfc463c231f68ec8c204f7711096c3c8a1749'
SEEDS = {
    '0x1b6900f0c': 'FontSizeInfo.update',
    '0x1b68f3b54': 'LabelTextStyleGroup.update',
    '0x1b7309ad0': 'LabelManager.resolveLabelScaleFactor',
    '0x1b68fbee0': 'LabelCoreStyleGroup.update',
    '0x1b68e8b94': 'CurvedTextLabelPart.placeGlyphsOnRoadPath',
    '0x1b67bb19c': 'CurvedTextLabelPart.populateQuadOffsets',
    '0x1b6b7bbd8': 'LineLabelFeature.minLabelSpacing',
    '0x1b64ad410': 'CartoStyle.applyStyle',
    '0x1b69e1184': 'UniLineLabelFeature.mergeAdditionalAttributes',
    '0x1b6a59e3c': 'LineLabelFeature.styleIndexForAttributes',
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def read_evidence(path, receipt):
    """Parse only producer-completed bytes verified against its exact receipt."""
    raw_bytes = path.read_bytes()
    if len(raw_bytes) != receipt['bytes'] or digest(raw_bytes) != receipt['sha256']:
        raise RuntimeError('Completed evidence differs from producer receipt: ' + str(path))
    raw = json.loads(raw_bytes)
    content = raw.get('structuredContent')
    if content is None:
        content = json.loads(next(item['text'] for item in raw['content']
                                  if item['type'] == 'text'))
    return raw, content, digest(raw_bytes)


def result(content):
    return content.get('normalized_result', content.get('result', content))


def atomic_json(path, value):
    data = json.dumps(value, sort_keys=True, indent=2, allow_nan=False).encode()
    temporary = path.with_suffix(path.suffix + '.new')
    temporary.write_bytes(data)
    os.replace(temporary, path)
    if path.read_bytes() != data:
        raise RuntimeError('Readback mismatch: ' + str(path))


class Trace:
    """Purpose: own resumable traversal and its watcher, never the REA engine.

    Invocation: main constructs one locked instance for the requested output.
    Contract: exact target digest, exclusive output lock, serial retained RPCs,
    validated dossiers and explicit unresolved obligations; no application writes.
    Verification: real cached FontSizeInfo dossier and repeat-run frontier checks.
    """

    def __init__(self, output, cached_only, load_cache=True):
        self.output = output
        self.cached_only = cached_only
        output.mkdir(parents=True, exist_ok=True)
        if output.stat().st_dev == Path('/').stat().st_dev:
            raise RuntimeError('Task output must be on the mounted data volume')
        self.lock = (output / 'run.lock').open('a')
        fcntl.flock(self.lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        self.path = output / 'state.json'
        self.state = json.loads(self.path.read_bytes()) if self.path.exists() else {
            'target_sha256': TARGET_SHA, 'frontier': list(SEEDS), 'nodes': {},
            'requests': {}, 'edges': [], 'boundaries': {}, 'errors': {},
        }
        if self.state['target_sha256'] != TARGET_SHA:
            raise RuntimeError('State belongs to a different target')
        self.cache = {}
        self.watch = None
        self.receipts = {}
        self.receipt_offset = 0
        self.receipt_buffer = b''
        self.update_receipts()
        self.owner = json.loads((SESSION / 'owner.json').read_bytes())
        # A separate evidence consumer can reuse this RPC/receipt owner without
        # retaining the full dossier cache in memory; normal tracing is unchanged.
        paths = sorted(set(EVIDENCE.glob('codex-roadlabel-*.json'))
                       | set(EVIDENCE.glob('codex-label-autotrace-*.json'))
                       | set(EVIDENCE.glob('label-trace-*.json'))) if load_cache else []
        for path in paths:
            receipt = self.receipts.get(path.stem)
            if receipt is None:
                continue
            raw, content, sha = read_evidence(path, receipt)
            if raw.get('isError'):
                continue
            if content.get('subject', {}).get('digest', {}).get('sha256') != TARGET_SHA:
                continue
            if content.get('operation') != 'analyze_function':
                continue
            address = content.get('parameters', {}).get('procedure')
            if address:
                self.cache[address] = (path, content, sha)
                request = self.state['requests'].get(path.stem.removeprefix('label-trace-'))
                if request is not None:
                    request['status'] = 'received'
                    request['sha256'] = sha
        self.save()

    def update_receipts(self):
        """Purpose: consume the canonical driver's completed-save notifications.
        Invocation: cache admission and live RPC readiness checks.
        Contract: retain partial log lines; only full path/size/hash receipts admit
        data. File existence alone never establishes completion. No sleeps/retries.
        Verification: original failed request's real completion receipt and live resume.
        """
        with (SESSION / 'session.out').open('rb') as stream:
            stream.seek(self.receipt_offset)
            data = self.receipt_buffer + stream.read()
            self.receipt_offset = stream.tell()
        lines = data.split(b'\n')
        self.receipt_buffer = lines.pop()
        for line in lines:
            try:
                receipt = json.loads(line)
            except (ValueError, UnicodeDecodeError):
                continue  # Non-receipt driver diagnostics cannot admit evidence.
            if not isinstance(receipt, dict) or not all(
                    key in receipt for key in ('output', 'path', 'bytes', 'sha256')):
                continue
            expected = EVIDENCE / (receipt['output'] + '.json')
            if Path(receipt['path']).resolve() == expected.resolve():
                self.receipts[receipt['output']] = receipt

    def completion(self, path):
        self.update_receipts()
        return self.receipts.get(path.stem)

    def save(self):
        atomic_json(self.path, self.state)

    def owner_alive(self):
        pid = self.owner['pid']
        path = Path('/proc') / str(pid)
        stat = (path / 'stat').read_text().rsplit(')', 1)[1].split()
        if stat[19] != self.owner['start_ticks']:
            raise RuntimeError('Retained driver PID was reused')
        command = (path / 'cmdline').read_bytes()
        if str(SESSION).encode() not in command:
            raise RuntimeError('Retained driver identity differs')

    def start_watch(self):
        if self.watch is None:
            self.watch = subprocess.Popen(
                ['inotifywait', '-m', '-q', '-e', 'modify', '-e', 'close_write', '-e', 'moved_to',
                 '--format', '%f', str(EVIDENCE), str(SESSION / 'session.out')], stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL)

    def rpc(self, operation, arguments, fresh=False):
        """Purpose: fetch evidence through the retained driver without duplicate RPCs.
        Invocation: identity check or a newly discovered function in run().
        Contract: persist admission, wait on filesystem events, recheck driver
        ownership every observation window; never cancel or restart the engine.
        Verification: existing FIFO/schema sample; live results retain tool errors.
        """
        key = digest(json.dumps([TARGET_SHA, operation, arguments], sort_keys=True).encode())
        if fresh:
            key += '-' + uuid.uuid4().hex
        request = self.state['requests'].get(key)
        if request is None:
            request = {'name': operation, 'arguments': arguments,
                       'output': 'label-trace-' + key, 'status': 'prepared'}
            self.state['requests'][key] = request
            self.save()
        path = EVIDENCE / (request['output'] + '.json')
        if self.completion(path) is None:
            self.owner_alive()
            self.start_watch()
            if request['status'] == 'prepared':
                if path.exists():
                    raise RuntimeError('Unreceipted existing evidence; preserve request ' + key)
                # Persist admission first. A crash in this interval remains explicit,
                # rather than replaying a potentially admitted expensive RPC.
                request['status'] = 'admission_pending'
                self.save()
                data = (json.dumps({k: request[k] for k in ('name', 'arguments', 'output')})
                        + '\n').encode()
                fd = os.open(SESSION / 'requests.fifo', os.O_WRONLY | os.O_NONBLOCK)
                try:
                    if len(data) > os.fpathconf(fd, 'PC_PIPE_BUF'):
                        raise RuntimeError('Request exceeds atomic FIFO write size')
                    if os.write(fd, data) != len(data):
                        raise RuntimeError('Incomplete FIFO request admission')
                finally:
                    os.close(fd)
                request['status'] = 'submitted'
                self.save()
            elif request['status'] == 'admission_pending':
                raise RuntimeError('Ambiguous interrupted admission; preserve request ' + key)
            while self.completion(path) is None:
                self.owner_alive()
                if self.watch.poll() is not None:
                    raise RuntimeError('Owned filesystem event watcher ended')
                readable, _, _ = select.select([self.watch.stdout], [], [], 30)
                if readable:
                    os.read(self.watch.stdout.fileno(), 65536)
                else:
                    self.report('waiting_for_retained_rpc')
        raw, content, sha = read_evidence(path, self.receipts[path.stem])
        request['status'] = 'received'
        request['sha256'] = sha
        self.save()
        if raw.get('isError'):
            raise RuntimeError('Retained tool error: ' + str(path))
        return path, content, sha

    def identify(self):
        if self.cached_only:
            return
        _, content, _ = self.rpc('binary_session', {}, fresh=True)
        identity = result(content)
        if not identity.get('open') or identity.get('sha256') != TARGET_SHA:
            raise RuntimeError('Retained engine target mismatch')

    @staticmethod
    def boundary(procedure):
        classification = procedure.get('classification', {})
        if classification.get('external'):
            return 'provider-classified external function'
        name = procedure.get('name', '')
        if name.startswith('std::') and 'md::' not in name and 'gss::' not in name:
            return 'standard-library boundary; not an application-rule proof'
        return None

    def consume(self, address, path, evidence, sha):
        """Purpose: expand a real dossier into the next dependency frontier.
        Invocation: run() after cached or live evidence retrieval.
        Contract: verify subject/address, preserve all call edges, classify explicit
        library boundaries and add unseen internal targets with no depth limit.
        Verification: actual FontSizeInfo produced seven edges and four new targets.
        """
        data = result(evidence)
        if not isinstance(data, dict) or not isinstance(data.get('procedure'), dict):
            raise RuntimeError('Unexpected analyze_function result: ' + str(path))
        if evidence.get('subject', {}).get('digest', {}).get('sha256') != TARGET_SHA:
            raise RuntimeError('Dossier target mismatch')
        procedure = data['procedure']
        if procedure['address'] != address:
            raise RuntimeError('Dossier procedure identity mismatch')
        code = data.get('pseudocode') or ''
        flow = data.get('native_value_flow') or {}
        node = {'name': procedure['name'], 'path': str(path), 'sha256': sha,
                'evidence_id': evidence.get('evidence_id'),
                'body_available': procedure.get('body', {}).get('available', False),
                'unresolved_calls': data.get('unresolved_calls', []),
                'value_flow_available': flow.get('available', False),
                'value_flow_truncated': flow.get('truncated', False),
                'coverage': evidence.get('relationship_coverage'),
                'limitations': data.get('limitations', []),
                'data_references': [ref for ref in data.get('outgoing_references', [])
                                    if ref.get('kind', {}).get('data')],
                'predicate_lines': [{'line': i + 1, 'text': line}
                                    for i, line in enumerate(code.splitlines())
                                    if re.search(r'\b(if|switch|case|return)\b|style.*Value|scale|zoom',
                                                 line, re.I)]}
        self.state['nodes'][address] = node
        if address in self.state['errors']:
            self.state.setdefault('recovered_errors', {})[address] = {
                'previous_error': self.state['errors'].pop(address),
                'recovery_evidence_id': evidence.get('evidence_id'),
            }
        neighbors = [('callee', item) for item in data.get('callees', [])]
        # Caller expansion is anchored at the named requirements roots. Expanding
        # callers of every allocator would sweep unrelated application entry points.
        if address in SEEDS:
            neighbors += [('root_caller', item) for item in data.get('callers', [])]
        for relation, target in neighbors:
            dest = target['address']
            edge = {'source': address, 'target': dest, 'relation': relation,
                    'evidence_id': evidence.get('evidence_id')}
            if edge not in self.state['edges']:
                self.state['edges'].append(edge)
            reason = self.boundary(target)
            if reason:
                self.state['boundaries'][dest] = {'name': target.get('name'), 'reason': reason}
            elif dest not in self.state['nodes'] and dest not in self.state['frontier']:
                self.state['frontier'].append(dest)
        self.state['frontier'].remove(address)
        self.save()
        self.report('tracing')

    def report(self, status):
        """Purpose: expose progress, source predicates and missing proof together.
        Invocation: each completed node, observation window and terminal pass.
        Contract: read-back checked mounted outputs; requirements stay unverified
        until runtime/context/data-flow obligations have independent evidence.
        Verification: cached pass and repeated resume retain identical graph counts.
        """
        nodes = self.state['nodes']
        report = {'status': status, 'target_sha256': TARGET_SHA,
                  'functions_collected': len(nodes), 'frontier': len(self.state['frontier']),
                  'edges': len(self.state['edges']), 'boundaries': len(self.state['boundaries']),
                  'errors': self.state['errors'],
                  'unresolved_calls': sum(len(n['unresolved_calls']) for n in nodes.values()),
                  'incomplete_value_flow': sum(not n['value_flow_available'] or n['value_flow_truncated']
                                               for n in nodes.values()),
                  'requirements_verified': False,
                  'proof_boundary': 'Static traversal and extracted predicates; runtime feature/context '
                                    'selection and indirect/data-flow obligations are not automatically proven.'}
        atomic_json(self.output / 'report.json', report)
        lines = ['# Native label requirements evidence', '',
                 'Status: evidence extraction, not certified behavioral equivalence.', '',
                 'Pending: actual town/road attributes, scaling context, indirect targets, '
                 'constant/data producers and comparison against original observations.', '']
        for address, node in nodes.items():
            lines += ['## ' + address + ' ' + node['name'],
                      'Evidence: ' + str(node['evidence_id']) + ' | ' + node['path'],
                      'SHA256: ' + node['sha256'], '```text']
            lines += [str(line['line']) + ': ' + line['text'] for line in node['predicate_lines']]
            lines += ['```', '']
        data = '\n'.join(lines).encode()
        path = self.output / 'requirements.md'
        temporary = path.with_suffix('.md.new')
        temporary.write_bytes(data)
        os.replace(temporary, path)
        if path.read_bytes() != data:
            raise RuntimeError('Requirements report readback failed')
        print(json.dumps({k: v for k, v in report.items() if k != 'errors'}), flush=True)

    def run(self):
        """Purpose: drain discovered work through the existing analysis capability.
        Invocation: CLI default live run or explicit cached-only verification.
        Contract: recoverable errors preserve the frontier; finally releases only
        this process's watcher/lock. REA remains loaded across every exit path.
        Verification: actual saved dossier, graph expansion and cached resume.
        """
        try:
            self.identify()
            while self.state['frontier']:
                available = next((a for a in self.state['frontier'] if a in self.cache), None)
                if self.cached_only and available is None:
                    self.report('cached_pass_complete_live_frontier_remains')
                    return
                address = available or self.state['frontier'][0]
                try:
                    if address in self.cache:
                        path, evidence, sha = self.cache[address]
                    else:
                        path, evidence, sha = self.rpc('analyze_function', {'procedure': address})
                    self.consume(address, path, evidence, sha)
                except Exception as error:
                    self.state['errors'][address] = str(error)
                    self.save()
                    self.report('needs_evidence_recovery')
                    raise
            self.report('resolved_call_traversal_complete_requirements_unproven')
        finally:
            if self.watch is not None:
                self.watch.terminate()
                self.watch.wait()
            fcntl.flock(self.lock, fcntl.LOCK_UN)
            self.lock.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cached-only', action='store_true')
    parser.add_argument('--output', type=Path, default=OUTPUT)
    arguments = parser.parse_args()
    Trace(arguments.output, arguments.cached_only).run()


if __name__ == '__main__':
    main()

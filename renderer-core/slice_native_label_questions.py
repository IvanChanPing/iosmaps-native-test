"""Backward data slices for the open native-label questions, in one command.

Purpose: narrow native investigation to definitions feeding observable outputs.
Invocation: python3 -B slice_native_label_questions.py; rerun as the tracer advances.
Contract: read one atomic tracer snapshot and its immutable hash-checked dossiers.
Use the provider's def-use graph, not pseudocode variable-name guesses. Retain
dead flags: Ghidra can mark actual syntax-tree members dead in this export.
Output: per-function data/predicate slices, question coverage and boundary report.
Memory aliases, indirect calls, runtime feature data and omitted IR remain open.
Verification: real dossier identity, operation counts, edges and closure checks;
no fabricated fixtures, new REA processes, native target execution or APK build.
"""
import collections
import hashlib
import json
from pathlib import Path
import re

from trace_native_label_requirements import TARGET_SHA, Trace, atomic_json, digest, result


BASE = Path('/mnt/HC_Volume_105518598/agent-work/verification/native-label-density-20261203')
STATE = BASE / 'automatic-trace/state.json'
OUTPUT = BASE / 'backward-slices'
QUESTIONS = {
    'font_size_and_scaling': {
        'question': 'Which definitions select font height and apply context/display scaling?',
        'roots': ['0x1b6900f0c', '0x1b68f3b54', '0x1b7309ad0', '0x1b69b5dc8'],
    },
    'zoom_visibility': {
        'question': 'Which definitions feed zoom bounds and text admission?',
        'roots': ['0x1b6901744', '0x1b67744a8', '0x1b67c6e4c'],
    },
    'highway_text_relative_to_road': {
        'question': 'Which definitions produce text height and road widths in their respective units?',
        'roots': ['0x1b6900f0c', '0x1b65216c8'],
    },
    'full_path_fit_and_orientation': {
        'question': 'Which definitions cause a full glyph run to fit, rotate or be rejected?',
        'roots': ['0x1b68e8b94', '0x1b67bb19c', '0x1b677390c'],
    },
    'repetition_spacing_and_priority': {
        'question': 'Which definitions select spacing and order duplicate road names?',
        'roots': ['0x1b6b7bbd8', '0x1b689d974', '0x1b69cac84'],
    },
    'city_and_town_style_selection': {
        'question': 'Which definitions select city conditions, style values and zoom ranges?',
        'roots': ['0x1b64ad410', '0x1b6a769c4', '0x1b6901744'],
        'selectors': ['styleQueryForFeatureAttributes', 'styleQueryForComponent'],
    },
    'actual_97th_street_input_binding': {
        'question': 'Which original feature attributes feed the actual road-name placement?',
        'roots': ['0x1b75d0afc', '0x1b6a3d9e8', '0x1b69e1184', '0x1b6a59e3c'],
        'external_requirement': 'The captured fixture does not contain97th St Transverse; '
                                'a code slice cannot fabricate that missing feature record.',
    },
    'terrain_anchor_and_depth_visibility': {
        'question': 'Which definitions attach the label/probe to terrain and determine occlusion?',
        'roots': ['0x1b754ad10'],
        'selectors': ['populatePointOcclusionQuery'],
        'external_requirement': 'GPU depth and terrain input need matching original runtime/data evidence.',
    },
}


def backward(seeds, predecessors):
    """Follow provider definition edges backward, with cycle-safe exact identity.
    Invocation: data sinks and the separately reported conservative predicate sinks.
    Contract: no register-name joining or inferred memory/call edges are introduced.
    Verification: callers check every incoming edge of the returned closure.
    """
    found = set(seeds)
    pending = list(seeds)
    while pending:
        for definition in predecessors.get(pending.pop(), ()):
            if definition not in found:
                found.add(definition)
                pending.append(definition)
    return found


def slice_function(address, node):
    """Extract backward slices and explicit boundaries from a real native dossier.
    Invocation: main's unique-function queue; each dossier is read once per pass.
    Contract: include STORE/RETURN data sinks and a separate CBRANCH envelope.
    A LOAD is a memory dependency boundary, not a proven reaching-store relation.
    Verification: source SHA, target/function identity, unique IDs and closure.
    """
    path = Path(node['path'])
    raw_bytes = path.read_bytes()
    if hashlib.sha256(raw_bytes).hexdigest() != node['sha256']:
        raise RuntimeError('Dossier changed: ' + str(path))
    evidence = json.loads(raw_bytes)['structuredContent']
    if evidence['subject']['digest']['sha256'] != TARGET_SHA:
        raise RuntimeError('Wrong native target')
    data = evidence['normalized_result']
    if data['procedure']['address'] != address:
        raise RuntimeError('Wrong native function')
    flow = data.get('native_value_flow') or {}
    operations = flow.get('operations', [])
    by_id = {operation['id']: operation for operation in operations}
    if len(by_id) != len(operations):
        raise RuntimeError('Provider returned duplicate operation identities')
    predecessors = collections.defaultdict(set)
    missing = []
    for edge in flow.get('def_use', []):
        if edge['definition'] not in by_id or edge['use'] not in by_id:
            missing.append(edge)
        else:
            predecessors[edge['use']].add(edge['definition'])
    sinks = [op['id'] for op in operations if op['opcode'] in ('STORE', 'RETURN')]
    predicates = [op['id'] for op in operations if op['opcode'] == 'CBRANCH']
    values = backward(sinks, predecessors)
    controls = backward(predicates, predecessors)
    selected = values | controls
    # This invariant is checked against the real exported graph, independently of
    # queue order. Missing provider edges remain reported rather than invented.
    for closure in (values, controls):
        if any(not predecessors.get(use, set()).issubset(closure) for use in closure):
            raise RuntimeError('Backward closure invariant failed')
    calls = [op for op in operations
             if op['id'] in selected and op['opcode'] in ('CALL', 'CALLIND')]
    loads = [op for op in operations if op['id'] in selected and op['opcode'] == 'LOAD']
    parameters = [use for use in flow.get('parameter_uses', []) if use['use'] in selected]
    constants = {}
    for operation in operations:
        if operation['id'] not in selected:
            continue
        for value in operation.get('inputs', []):
            if value.get('kind') == 'constant':
                key = (value.get('constant_hex'), value.get('size_bytes'))
                constants.setdefault(key, []).append(operation['id'])
    direct_targets = set()
    for operation in calls:
        inputs = operation.get('inputs', [])
        if operation['opcode'] == 'CALL' and inputs:
            target = inputs[0].get('location')
            if isinstance(target, str) and re.fullmatch(r'0x[0-9a-f]+', target):
                direct_targets.add(target)
    result = {
        'function': address, 'name': node['name'], 'evidence_id': evidence['evidence_id'],
        'source_path': str(path), 'source_sha256': node['sha256'],
        'provider_operations': len(operations), 'provider_edges': len(flow.get('def_use', [])),
        'data_sinks': sinks, 'predicate_sinks': predicates,
        'data_slice_ids': sorted(values), 'predicate_slice_ids': sorted(controls),
        'operations': [op for op in operations if op['id'] in selected],
        'edges': [edge for edge in flow.get('def_use', [])
                  if edge['definition'] in selected and edge['use'] in selected],
        'parameter_frontier': parameters, 'memory_read_frontier': loads,
        'call_frontier': calls, 'direct_call_targets': sorted(direct_targets),
        'constant_frontier': [{'hex': key[0], 'bytes': key[1], 'uses': uses}
                              for key, uses in constants.items()],
        'provider_missing_edges': missing, 'provider_truncated': flow.get('truncated', False),
        'provider_flow_available': flow.get('available', False),
        'provider_omitted_operations_lower_bound': flow.get('omitted_operations_lower_bound', 0),
        'provider_known_omitted_inputs': flow.get('known_omitted_inputs', 0),
        'provider_known_omitted_edges': flow.get('known_omitted_edges', 0),
        'limitations': flow.get('limitations', []),
        'scope': 'Intraprocedural exported def-use closure. Predicate envelope is conservative, '
                 'not a computed control-dependence graph. Calls, aliasing and runtime inputs '
                 'remain explicit; no argument-to-parameter binding is guessed.',
    }
    return result


def acquire_required(required, state):
    """Fetch missing question roots through the existing canonical RPC owner.
    Invocation: main after freezing the tracer snapshot and declaring all roots.
    Contract: no duplicate engine or overwritten evidence; resume already-submitted
    requests and retain separately acquired dossiers for repeat runs. One RPC at a
    time; the retained driver serializes this with the ongoing trace. No full cache
    import or mutation of the running tracer's frontier.
    Verification: real missing-root retrieval, receipt hashes and root reconciliation.
    """
    nodes = state['nodes']
    if required.issubset(nodes):
        return
    reader = Trace(OUTPUT / 'native-fetch', False, load_cache=False)
    try:
        reader.identify()
        saved = reader.state.setdefault('slice_dossiers', {})
        for address in sorted(required - nodes.keys()):
            if address in saved:
                nodes[address] = saved[address]
                continue
            arguments = {'procedure': address}
            key = digest(json.dumps([TARGET_SHA, 'analyze_function', arguments], sort_keys=True).encode())
            pending = state['requests'].get(key)
            if pending is not None:
                reader.state['requests'][key] = dict(pending)
                reader.save()
            path, evidence, sha = reader.rpc('analyze_function', arguments, fresh=pending is None)
            data = result(evidence)
            if data['procedure']['address'] != address:
                raise RuntimeError('Fetched root identity differs')
            node = {'name': data['procedure']['name'], 'path': str(path), 'sha256': sha}
            saved[address] = node
            reader.save()
            nodes[address] = node
            print('ACQUIRED', address, node['name'], flush=True)
    finally:
        if reader.watch is not None:
            reader.watch.terminate()
            reader.watch.wait()
        reader.lock.close()


def main():
    """Slice every declared open question and all available discovered call producers.
    Contract: one frozen state snapshot; never mutate the live tracer or its queue.
    Acquire missing required roots, retaining dependency gaps in a follow-up list.
    A covered question is not a solved one.
    Verification: reconcile every root identity and verify each saved result's bytes.
    """
    OUTPUT.mkdir(parents=True, exist_ok=True)
    if OUTPUT.stat().st_dev == Path('/').stat().st_dev:
        raise RuntimeError('Slice output must remain on the data volume')
    snapshot_bytes = STATE.read_bytes()
    state = json.loads(snapshot_bytes)
    if state['target_sha256'] != TARGET_SHA:
        raise RuntimeError('Tracer snapshot belongs to another target')
    nodes = state['nodes']
    questions = {}
    for key, question in QUESTIONS.items():
        roots = set(question['roots'])
        for address, node in nodes.items():
            if any(selector in node['name'] for selector in question.get('selectors', [])):
                roots.add(address)
        questions[key] = dict(question, required_roots=sorted(roots),
                              available_roots=sorted(roots & nodes.keys()),
                              missing_roots=sorted(roots - nodes.keys()))
    required = {address for question in questions.values() for address in question['required_roots']}
    acquire_required(required, state)
    for question in questions.values():
        roots = set(question['required_roots'])
        question['available_roots'] = sorted(roots & nodes.keys())
        question['missing_roots'] = sorted(roots - nodes.keys())
    queue = collections.deque(sorted(required & nodes.keys()))
    sliced = {}
    missing_dependencies = set(required - nodes.keys())
    while queue:
        address = queue.popleft()
        if address in sliced:
            continue
        value = slice_function(address, nodes[address])
        path = OUTPUT / (address + '.json')
        atomic_json(path, value)
        sliced[address] = {
            'name': value['name'], 'path': str(path),
            'operations': value['provider_operations'],
            'data_slice_operations': len(value['data_slice_ids']),
            'predicate_slice_operations': len(value['predicate_slice_ids']),
            'memory_boundaries': len(value['memory_read_frontier']),
            'call_boundaries': len(value['call_frontier']),
            'truncated': value['provider_truncated'],
            'flow_available': value['provider_flow_available'],
            'missing_edges': len(value['provider_missing_edges']),
        }
        for target in value['direct_call_targets']:
            if target in nodes and target not in sliced:
                queue.append(target)
            elif target not in nodes:
                missing_dependencies.add(target)
    for question in questions.values():
        question['sliced_roots'] = [address for address in question['required_roots'] if address in sliced]
        question['status'] = 'slices_produced_open_boundaries' if not question['missing_roots'] else 'missing_native_dossiers'
    report = {
        'source_snapshot_sha256': hashlib.sha256(snapshot_bytes).hexdigest(),
        'target_sha256': TARGET_SHA, 'questions_expected': len(QUESTIONS),
        'questions_reported': len(questions), 'questions': questions,
        'required_root_count': len(required), 'available_root_count': len(required & nodes.keys()),
        'functions_sliced': len(sliced), 'functions': sliced,
        'missing_dossiers': sorted(missing_dependencies),
        'exact_requirements_verified': False,
        'boundary': 'Real native backward slices produced; complete def-use closure is not '
                    'proof of memory aliasing, interprocedural ABI bindings or actual feature selection.',
    }
    atomic_json(OUTPUT / 'report.json', report)
    print(json.dumps({key: report[key] for key in (
        'questions_expected', 'questions_reported', 'required_root_count',
        'available_root_count', 'functions_sliced', 'missing_dossiers',
        'exact_requirements_verified')}, indent=2))
    for key, question in questions.items():
        print(key, len(question['sliced_roots']), '/', len(question['required_roots']), question['status'])


if __name__ == '__main__':
    main()

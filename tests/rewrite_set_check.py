"""Rewrite check of a docs rewrite query set: every file of
`<System>/queries/rewrite/<workload>/` through CICO; nothing is executed.

  python3 tests/rewrite_set_check.py --system neug|kuzu|neo4j --output OUT.json
      [--workloads ldbc-bi lsqb finbench hetionet tpch]

Catalog: each query is checked in its own session holding only the indexes
it should be rewritten with (own_catalog): the scripts of its own NeuG index
directory, plus the scripts defining an index table or column those FILLs
read (BI4_MESSAGE_COUNT reads ROOT_POST).  Indexes of other queries are not
registered, so they neither help nor compete.

Success: a file succeeds only when its rewrite reads every index the
baseline query should be rewritten with (expected_slots): every FILL of the
query's own NeuG index directory, NeuG/queries/index/<workload>/<query>/
(bi-17.cypher -> bi17/, tcr-7.cypher -> tcr7/).  FILLs with the same
definition form one slot (EQUIVALENT), and alternatives that replace the same
pattern are excluded with their reason (EXCLUDED).  Being rewritten with only
some of them is reported, but is not a success.

Per file: whether a statement is rewritten, the indexes read, and for a
query the manifest pins to indexes (engines.neug.rewrite_targets) whether
every pinned index is read.  Setup / graph-projection files run first in
every session, so their DDL is in the schema.  With --system neug every rewritten statement is
compiled again with the NeuG compiler against the indexed catalog.

Parameters: Kuzu/Neo4j, sample 0 of the shared manifests (workloads.parameters);
NeuG, as tests/neug_coverage.py (the NeuG runner's conversion and `{}`
templates); NeuG TPC-H queries get literals, like NeuG/scripts/benchmark/run_tpch.py.
"""
import argparse
import collections
import dataclasses
import json
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from cico import IndexMiddleware  # noqa: E402
from cico.statements import classify, split_script, strip_comments  # noqa: E402
import kuzu_optimized_coverage as K  # noqa: E402
import workloads as W  # noqa: E402

SETUP = ('-setup', '-create-graph', '-project-graph')
DEFAULT_WORKLOADS = ['ldbc-bi', 'lsqb', 'finbench', 'hetionet', 'tpch']


INDEX_ROOT = W.DOCS / 'NeuG/queries/index'
FILL_ID = re.compile(r'\bFILL\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(([^)]*)\)\s*FROM', re.I)

# The same FILL up to naming: reading any member fills the slot.
EQUIVALENT = [
    # BI14: case2 is case1 with the two persons swapped (pA's message replied
    # to by pB's comment = pB's comment replying to pA's message); case4 is
    # case3 swapped (pB's message liked by pA = pA liking pB's message).
    {'KNOWS(bi14_case1_fwd)', 'KNOWS(bi14_case2_rev)'},
    {'KNOWS(bi14_case1_rev)', 'KNOWS(bi14_case2_fwd)'},
    {'KNOWS(bi14_case3_fwd)', 'KNOWS(bi14_case4_rev)'},
    {'KNOWS(bi14_case3_rev)', 'KNOWS(bi14_case4_fwd)'},
]

# FILLs of a query's directory that are alternatives for one pattern: a
# rewrite reads at most one of them, so they are not all expected.
EXCLUDED = {
    'ldbc-bi/bi-17.cypher': {
        'ROOT_POST()': 'alternative to ROOT_FORUM(): ROOT_FORUM() replaces the whole '
                       'message-[:REPLYOF*0..]->post<-[:CONTAINEROF]-forum path whose first '
                       'half ROOT_POST() would replace'},
}


def fill_ids(path):
    text = re.sub(r'/\*.*?\*/', '', path.read_text(), flags=re.S)
    text = re.sub(r'//[^\n]*', '', text)
    return [f"{m[1]}({','.join(c.strip() for c in m[2].split(',') if c.strip())})"
            for m in FILL_ID.finditer(text)]


def expected_slots(workload, rel):
    """[[index id, equivalent ids...], ...]: the indexes the baseline query
    `rel` of `workload` should be rewritten with, one slot per FILL."""
    stem = Path(rel).stem
    for name in (stem, stem.replace('-', '')):
        directory = INDEX_ROOT / workload / name
        if directory.is_dir():
            break
    else:
        return []
    excluded = EXCLUDED.get(f'{workload}/{rel}', {})
    slots = []
    for path in sorted(directory.glob('*.cypher')):
        for index in fill_ids(path):
            if index in excluded or any(index in slot for slot in slots):
                continue
            group = next((g for g in EQUIVALENT if index in g), {index})
            slots.append([index] + sorted(group - {index}))
    return slots


def slots_missing(slots, read):
    return [slot[0] for slot in slots if not set(slot) & set(read)]


def pinned_targets():
    """{'ldbc-bi/bi-4.cypher': ['ROOT_POST', 'BI4_FORUM_COUNTRY_MEMBERS', ...]}."""
    path = W.DOCS / 'experiments/exp-1/manifest.json'
    if not path.is_file():
        return {}
    out = {}
    for q in json.loads(path.read_text()).get('queries', []):
        neug = q.get('engines', {}).get('neug', {})
        if neug.get('rewrite_targets') and neug.get('baseline'):
            rel = K.manifest_path(neug['baseline']).split('/queries/baseline/', 1)[1]
            out[rel] = [t.strip() for t in neug['rewrite_targets'].split(',') if t.strip()]
    return out


def pin_read(target, indexes):
    """A pinned target ('PERSON.countryName', 'ROOT_POST') is read when an index
    id ('PERSON(countryName)', 'ROOT_POST()') of the same table carries it."""
    table, _, column = target.partition('.')
    for index in indexes:
        m = re.fullmatch(r'([^(]+)\((.*)\)', index)
        name, columns = (m[1], [c.strip() for c in m[2].split(',') if c.strip()]) if m else (index, [])
        if name.upper() == table.upper() and (not column or column in columns):
            return True
    return False


def literal(value):
    if isinstance(value, str):
        return "'" + value.replace('\\', '\\\\').replace("'", "\\'") + "'"
    return repr(value)


class Session:
    """Middleware session plus the parameter conventions of one system."""

    def __init__(self, system, workload):
        self.system, self.workload = system, workload
        K.SYSTEM = 'kuzu' if system == 'neug' else system   # index parameters as in the coverage runs
        if system == 'neug':
            import neug_coverage as NC
            self.NC = NC
            schema = W.schema_path(workload) if W.WORKLOADS[workload].get('graph') else NC.neug_schema(workload)
            self.mw = IndexMiddleware(schema, dialect='neug', constraints=K.constraints_for(workload))
            if workload in NC.RUNNER_NAMES:
                R = self.R = NC.neug_runner()
                base = R.workload_for_query_set(R.WORKLOADS[NC.RUNNER_NAMES[workload]], 'baseline')
                self.wl = dataclasses.replace(base, query_dir=self.root())
        else:
            self.mw = K.new_middleware(workload)

    def root(self):
        return W.DOCS / W.SYSTEM_DIRS[self.system] / 'queries/rewrite' / self.workload

    def statements(self, path):
        """[(statement, parameters)] of a rewrite file."""
        rel = str(path.relative_to(self.root()))
        base = W.DOCS / W.SYSTEM_DIRS[self.system] / 'queries/baseline' / self.workload / rel
        if self.system == 'neug' and self.workload == 'tpch':
            values = W.parameters('tpch', str(path), None)
            text = re.sub(r'\$([A-Za-z_]\w*)', lambda m: literal(values[m[1]]), strip_comments(path.read_text()))
            return [(s, None) for s in split_script(text) if classify(s) != 'noop']
        if self.system == 'neug':
            R, NC = self.R, self.NC
            text = R.strip_query(path.read_text())
            values, display = NC.case_parameters(self.workload, NC.case_of(rel))
            if '{}' in text:
                text, params = R.fill_template(self.wl, rel, text, {**display, **values}), {}
            else:
                params = R.params_used_by(text, values)
        else:
            text = path.read_text()
            params = W.parameters(self.workload, str(base if base.is_file() else path), text) or {}
        return [(s, {k: v for k, v in params.items() if '$' + k in s} or None)
                for s in split_script(text) if classify(s) != 'noop']

    def compile_error(self, cypher, params):
        return self.NC.compile_error(self.mw, cypher, params) if self.system == 'neug' else None


REL_TABLE = re.compile(r'\bCREATE\s+REL\s+TABLE(?:\s+IF\s+NOT\s+EXISTS)?\s+([A-Za-z_]\w*)', re.I)


def own_catalog(workload, rel):
    """Index scripts (relative to NeuG/queries/index/<workload>) registered for
    query `rel`: its own directory, and transitively, for an index relation
    `[:T]` or index column `.c` a registered FILL reads but no registered
    script defines, the script defining it with the fewest FILLs."""
    root = INDEX_ROOT / workload
    stem = Path(rel).stem
    own = next((root / n for n in (stem, stem.replace('-', '')) if (root / n).is_dir()), None)
    if own is None:
        return set()
    texts = {f'{p.parent.name}/{p.name}': strip_comments(p.read_text())
             for p in sorted(root.glob('*/*.cypher'))}

    def defines(text):
        names = {m[1].upper() for m in REL_TABLE.finditer(text)}
        for m in FILL_ID.finditer(text):
            names |= {c.strip().upper() for c in m[2].split(',') if c.strip()} or {m[1].upper()}
        return names

    chosen = {f'{own.name}/{p.name}' for p in own.glob('*.cypher')}
    while True:
        defined = set().union(*(defines(texts[n]) for n in chosen))
        used = set()
        for n in chosen:
            for m in FILL_ID.finditer(texts[n]):
                body = texts[n][m.end():]
                used |= {u.upper() for u in re.findall(r'\[\s*\w*\s*:\s*([A-Za-z_]\w*)', body)}
                used |= {u.upper() for u in re.findall(r'\.\s*([A-Za-z_]\w*)', body)}
        missing = used - defined
        extra = None
        for name in sorted(missing):
            owners = [n for n in texts if n not in chosen and name in defines(texts[n])]
            if owners:
                extra = min(owners, key=lambda n: (len(FILL_ID.findall(texts[n])), n))
                break
        if extra is None:
            return chosen
        chosen.add(extra)


def check_file(session, mw, path, pins):
    rel = str(path.relative_to(session.root()))
    slots = expected_slots(session.workload, rel)
    rows = []
    for statement, params in session.statements(path):
        r = mw.execute(statement, parameters=params).to_dict()
        row = {k: r.get(k) for k in ('kind', 'rewritten', 'reason', 'route', 'indexes', 'detail', 'cypher')}
        if r.get('rewritten') and r.get('cypher'):
            row['compile_error'] = session.compile_error(r['cypher'], params)
        rows.append(row)
    read = sorted({i for r in rows if r['rewritten'] for i in r['indexes'] or []})
    rewritten = any(r['rewritten'] for r in rows)
    missing = slots_missing(slots, read if rewritten else [])
    return dict(file=rel, rewritten=rewritten, indexes=read,
                expected=slots, expected_missing=missing, complete=rewritten and not missing,
                pins=pins, pins_missing=[t for t in pins or [] if not pin_read(t, read)],
                compile_errors=[r['compile_error'] for r in rows if r.get('compile_error')],
                statements=rows)


def run(system, workload, pins):
    """Every query in its own session, holding only its own catalog."""
    out = dict(system=system, workload=workload, files=[], indexes=[])
    root = W.DOCS / W.SYSTEM_DIRS[system] / 'queries/rewrite' / workload
    paths = sorted(root.rglob('*.cypher'))
    setup = [p for p in paths if any(x in p.stem for x in SETUP)]
    for path in paths:
        if path in setup:
            continue
        rel = str(path.relative_to(root))
        files = own_catalog(workload, rel)
        session = Session(system, workload)
        with session.mw as mw:
            indexes = K.register_indexes(mw, workload, files=files) if files else []
            for p in setup:
                check_file(session, mw, p, None)
            row = check_file(session, mw, path, pins.get(f'{workload}/{rel}'))
        row['catalog'] = sorted(files)
        row['index_failures'] = [e for e in indexes if not e['ok']]
        out['indexes'] += [dict(e, query=rel) for e in indexes]
        out['files'].append(row)
    out['files'].sort(key=lambda f: f['file'])
    return out


def summarize(report):
    lines, total = [], collections.Counter()
    for res in report:
        fills = [e for e in res['indexes'] if e['kind'] == 'fill']
        registered = {e['index_id'] for e in fills if e['ok']}
        read = {i for f in res['files'] for i in f['indexes']}
        done = [f for f in res['files'] if f['rewritten']]
        complete = [f for f in res['files'] if f['complete']]
        pinned = [f for f in res['files'] if f['pins']]
        pin_ok = [f for f in pinned if f['rewritten'] and not f['pins_missing']]
        bad = [f for f in done if f['compile_errors']]
        lines.append(f"== {res['system']} {res['workload']}: success (every expected index read) "
                     f"{len(complete)}/{len(res['files'])}; rewritten {len(done)}/{len(res['files'])}; "
                     f"pinned indexes read {len(pin_ok)}/{len(pinned)}; FILL {len(registered)} "
                     f"registered, {len(registered & read)} read" + (f"; {len(bad)} outputs do not compile" if bad else ''))
        for f in res['files']:
            for e in f.get('index_failures') or []:
                lines.append(f"   [index fail] {f['file']}: {e['file']} {e['reason']}: {(e.get('detail') or '')[:100]}")
            first = next((r for r in f['statements'] if r['kind'] == 'query' and not r['rewritten']), {})
            mark = ('!! ' if f['compile_errors'] else 'ok ' if f['complete'] else '-- ') if f['rewritten'] else 'NO '
            note = ','.join(f['indexes'])[:100] if f['rewritten'] else f"{first.get('reason')}: {(first.get('detail') or '')[:100]}"
            lines.append(f"   {mark}{f['file']:30} {note}")
            if f['rewritten'] and f['expected_missing']:
                lines.append(f"      expected but not read: {', '.join(f['expected_missing'])}")
            if f['pins_missing']:
                lines.append(f"      pinned but not read: {', '.join(f['pins_missing'])}")
            for error in f['compile_errors']:
                lines.append(f"      output does not compile: {error[:200]}")
        if registered - read:
            lines.append('   registered, not read: ' + ', '.join(sorted(registered - read)))
        total.update(files=len(res['files']), done=len(done), complete=len(complete),
                     pinned=len(pinned), pin_ok=len(pin_ok), bad=len(bad))
    lines.append(f"TOTAL: success (every expected index read) {total['complete']}/{total['files']}; "
                 f"rewritten {total['done']}/{total['files']}; pinned indexes read "
                 f"{total['pin_ok']}/{total['pinned']}; outputs that do not compile {total['bad']}")
    return '\n'.join(lines)


def main(argv=None):
    parser = argparse.ArgumentParser()
    parser.add_argument('--system', required=True, choices=['neug', 'kuzu', 'neo4j'])
    parser.add_argument('--workloads', nargs='*', default=DEFAULT_WORKLOADS)
    parser.add_argument('--output', required=True)
    args = parser.parse_args(argv)
    pins = pinned_targets()
    report = [run(args.system, w, pins) for w in args.workloads
              if (W.DOCS / W.SYSTEM_DIRS[args.system] / 'queries/rewrite' / w).is_dir()]
    json.dump(report, open(args.output, 'w'), indent=1, ensure_ascii=False, default=str)
    text = summarize(report)
    Path(args.output).with_suffix('.txt').write_text(text + '\n')
    print(text)


if __name__ == '__main__':
    main()

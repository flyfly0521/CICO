"""Rewrite check of a docs rewrite query set: every file of
`<System>/queries/rewrite/<workload>/` through CICO; nothing is executed.

  python3 tests/rewrite_set_check.py --system neug|kuzu|neo4j --output OUT.json
      [--workloads ldbc-bi lsqb finbench hetionet tpch]

Catalog: the workload's NeuG indexes, as the coverage runs register them
(kuzu_optimized_coverage.register_indexes), restricted to the Exp-1 NeuG
catalog of experiments/exp-1/manifest.json when the docs checkout has one
(catalog_files); TPC-H uses every q<N>/ script with sample 0 parameters.

Per file: whether a statement is rewritten, the indexes read, and for a
query the manifest pins to indexes (engines.neug.rewrite_targets, the indexes
NeuG, Neo4j+ and Kuzu+ read in Exp-1) whether every pinned index is read.
A pinned query is checked in its own session holding only its pinned
catalog (pinned_catalog), as Exp-1 restricts PathFold to those indexes; when
that falls short, its result against the whole catalog is reported too.
Setup / graph-projection files run before the queries of the workload, so
their DDL is in the schema.  With --system neug every rewritten statement is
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


def pinned_catalog(workload, rel, targets, catalog):
    """The index scripts a pinned query may use (Exp-1 restricts PathFold to
    the pinned indexes): the query's scripts in NeuG/queries/automatic-selected.json
    (NeuG's own per-query selection, dependencies such as ROOT_POST included)
    and the catalog scripts that define a pinned target."""
    root = W.DOCS / 'NeuG/queries/index' / workload
    files = set()
    selected = W.DOCS / 'NeuG/queries/automatic-selected.json'
    if selected.is_file():
        for q in json.loads(selected.read_text()).get('queries', []):
            if q.get('baseline') == f'baseline/{workload}/{rel}':
                files |= {p.split(f'index/{workload}/', 1)[1] for p in q.get('index', []) + q.get('parameter_index', [])}
    candidates = catalog if catalog is not None else {
        str(p.relative_to(root)) for p in root.glob('*/*.cypher')}
    for name in sorted(candidates):
        text = strip_comments((root / name).read_text())
        for target in targets:
            table, _, column = target.partition('.')
            if column:
                defined = any(column in [c.strip() for c in m[1].split(',')] for m in re.finditer(
                    rf'\bFILL\s+{re.escape(table)}\s*\(([^)]*)\)', text, re.I))
            else:
                defined = re.search(rf'\b(FILL|CREATE\s+REL\s+TABLE(\s+IF\s+NOT\s+EXISTS)?)\s+{re.escape(table)}\b',
                                    text, re.I) is not None
            if defined:
                files.add(name)
    return files


def check_file(session, mw, path, pins):
    rel = str(path.relative_to(session.root()))
    rows = []
    for statement, params in session.statements(path):
        r = mw.execute(statement, parameters=params).to_dict()
        row = {k: r.get(k) for k in ('kind', 'rewritten', 'reason', 'route', 'indexes', 'detail', 'cypher')}
        if r.get('rewritten') and r.get('cypher'):
            row['compile_error'] = session.compile_error(r['cypher'], params)
        rows.append(row)
    read = sorted({i for r in rows if r['rewritten'] for i in r['indexes'] or []})
    return dict(file=rel, rewritten=any(r['rewritten'] for r in rows), indexes=read,
                pins=pins, pins_missing=[t for t in pins or [] if not pin_read(t, read)],
                compile_errors=[r['compile_error'] for r in rows if r.get('compile_error')],
                statements=rows)


def run(system, workload, pins):
    """Unpinned files against the workload catalog (one session); a pinned
    query in its own session with only its pinned catalog."""
    session = Session(system, workload)
    out = dict(system=system, workload=workload, files=[])
    catalog = K.catalog_files(workload)
    root = session.root()
    paths = sorted(root.rglob('*.cypher'), key=lambda p: (not any(s in p.stem for s in SETUP), str(p)))
    pinned = {p: pins[f'{workload}/{p.relative_to(root)}'] for p in paths if f'{workload}/{p.relative_to(root)}' in pins}
    full = {}
    with session.mw as mw:
        out['catalog'] = sorted(catalog) if catalog is not None else 'all'
        out['indexes'] = K.register_indexes(mw, workload, files=catalog)
        for path in paths:
            row = check_file(session, mw, path, pinned.get(path))
            if path in pinned:
                full[path] = row      # reported when the pinned catalog falls short
            else:
                out['files'].append(row)
    for path, targets in pinned.items():
        rel = str(path.relative_to(root))
        files = pinned_catalog(workload, rel, targets, catalog)
        local = Session(system, workload)
        with local.mw as mw:
            indexes = K.register_indexes(mw, workload, files=files)
            row = check_file(local, mw, path, targets)
        row['catalog'] = sorted(files)
        row['index_failures'] = [e for e in indexes if not e['ok']]
        if not row['rewritten'] or row['pins_missing']:
            f = full[path]
            row['full_catalog'] = dict(rewritten=f['rewritten'], indexes=f['indexes'],
                                       pins_missing=f['pins_missing'], statements=f['statements'])
        out['files'].append(row)
    out['files'].sort(key=lambda f: f['file'])
    return out


def summarize(report):
    lines, total = [], collections.Counter()
    for res in report:
        fills = [e for e in res['indexes'] if e['kind'] == 'fill']
        registered = {e['index_id'] for e in fills if e['ok']}
        registered |= {i for f in res['files'] if f.get('catalog') for i in f['indexes']}
        read = {i for f in res['files'] for i in f['indexes']}
        done = [f for f in res['files'] if f['rewritten']]
        pinned = [f for f in res['files'] if f['pins']]
        pin_ok = [f for f in pinned if f['rewritten'] and not f['pins_missing']]
        bad = [f for f in done if f['compile_errors']]
        lines.append(f"== {res['system']} {res['workload']}: rewritten {len(done)}/{len(res['files'])}; "
                     f"pinned indexes read {len(pin_ok)}/{len(pinned)}; FILL {len(registered)}/{len(fills)} "
                     f"registered, {len(registered & read)} read" + (f"; {len(bad)} outputs do not compile" if bad else ''))
        for e in res['indexes']:
            if not e['ok']:
                lines.append(f"   [index fail] {e['file']:32} {e['reason']}: {(e.get('detail') or '')[:120]}")
        for f in res['files']:
            for e in f.get('index_failures') or []:
                lines.append(f"   [pinned catalog index fail] {f['file']}: {e['file']} {e['reason']}: {(e.get('detail') or '')[:100]}")
            first = next((r for r in f['statements'] if r['kind'] == 'query' and not r['rewritten']), {})
            mark = ('!! ' if f['compile_errors'] or f['pins_missing'] else 'ok ') if f['rewritten'] else 'NO '
            note = ','.join(f['indexes'])[:100] if f['rewritten'] else f"{first.get('reason')}: {(first.get('detail') or '')[:100]}"
            lines.append(f"   {mark}{f['file']:30} {note}")
            if f['pins_missing']:
                lines.append(f"      pinned but not read: {', '.join(f['pins_missing'])}")
            if f.get('full_catalog'):
                g = f['full_catalog']
                lines.append(f"      with the whole catalog: {'rewritten, reads ' + ','.join(g['indexes'])[:90] if g['rewritten'] else 'not rewritten'}")
            for error in f['compile_errors']:
                lines.append(f"      output does not compile: {error[:200]}")
        if registered - read:
            lines.append('   registered, not read: ' + ', '.join(sorted(registered - read)))
        total.update(files=len(res['files']), done=len(done), pinned=len(pinned), pin_ok=len(pin_ok), bad=len(bad))
    lines.append(f"TOTAL: rewritten {total['done']}/{total['files']}; pinned indexes read "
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

"""IncGQ-experiment-docs workloads: schema, FILL scripts, queries and parameters.

Paths default to the lab server layout and can be overridden with
CICO_DOCS (experiment docs checkout) and CICO_NEUG_DBS (NeuG databases whose
graph.yaml is the middleware schema).  Parameters are taken from the shared
manifests (`parameters/*/experiment-benchmark.csv`) and converted exactly like
the docs' Kuzu runner (`Kuzu/scripts/benchmark/run_workload.py`), falling back
to that runner's defaults for parameters a manifest does not list.
"""
import csv
import glob
import json
import os
import re
import sys
from pathlib import Path

DOCS = Path(os.environ.get('CICO_DOCS', '/mnt/sdb1/feiyang/IncGQ-experiment-docs'))
NEUG_DBS = Path(os.environ.get('CICO_NEUG_DBS', '/mnt/sdb1/feiyang/databases'))
PROFILES = Path(__file__).resolve().parents[1] / 'profiles'
# Target-system schemas (`python -m cico schema --kuzu DB`); NeuG's otherwise.
SCHEMAS = Path(os.environ.get('CICO_SCHEMAS', '/mnt/sdb1/feiyang/cico_work/schemas'))

WORKLOADS = {
    'hetionet': dict(schema='hetionet', runner='hetionet', manifest=None,
                     index=['hetionet/*/index.cypher'], mapping='hetionet-neo4j.yaml'),
    'ldbc-bi': dict(schema='bi_sf1', runner='bi-sf1', manifest='bi-sf1',
                    index=['ldbc-bi/index.cypher'], mapping='ldbc-snb-neo4j.yaml'),
    'ldbc-ic': dict(schema='ic_sf0.1', runner='ic-sf1', manifest='ic-sf1',
                    index=['ldbc-ic/*/index.cypher'], mapping='ldbc-snb-neo4j.yaml'),
    'lsqb': dict(schema='lsqb_sf1', runner='lsqb-sf1', manifest=None,
                 index=['lsqb/*/index.cypher'], mapping='lsqb-neo4j.yaml'),
    'finbench': dict(schema='finbench_sf1', runner='finbench-sf1', manifest='finbench-sf1',
                     index=['finbench/*/index.cypher'], mapping='finbench-neo4j.yaml'),
    # TPC-H: one graph schema for all three systems (the Kuzu and Neo4j imports
    # are generated from the NeuG import config); parameters are the shared
    # manifest's JSON values, no runner conversion.
    'tpch': dict(schema=None, runner=None, manifest='tpch-sf1',
                 index=['tpch/*/index.cypher'], mapping='tpch-neo4j.yaml',
                 graph='NeuG/scripts/import/configs/tpch/graph-tpch.yaml'),
}
SYSTEM_DIRS = {'kuzu': 'Kuzu', 'neo4j': 'Neo4j', 'neug': 'NeuG'}
SKIP = re.compile(r'(setup|create-graph|drop-graph|without-precomputation|README)', re.I)


def schema_path(workload):
    if WORKLOADS[workload].get('graph'):
        return DOCS / WORKLOADS[workload]['graph']
    target = SCHEMAS / f'{workload}.yaml'
    return target if target.is_file() else NEUG_DBS / WORKLOADS[workload]['schema'] / 'graph.yaml'


def mapping_path(workload):
    return PROFILES / WORKLOADS[workload]['mapping']


def index_script(workload):
    """All NeuG FILL/DDL scripts of a workload, concatenated in path order."""
    files = sorted({f for p in WORKLOADS[workload]['index']
                    for f in glob.glob(str(DOCS / 'NeuG/queries/index' / p))})
    return '\n'.join(Path(f).read_text().rstrip().rstrip(';') + ';' for f in files)


# Semantics-preserving edits of docs baseline queries are kept in the docs
# repository next to baseline: <System>/queries/input/<workload>/<file>, with the
# baseline file name.  A baseline query with an input version is replaced by it.
# Each edit is checked against the baseline original on the real system
# (tests/kuzu_query_edit_check.py, tests/equivalence_check.py).
# CICO_QUERY_INPUT=0 (or the former CICO_QUERY_OVERLAY='') disables them.
USE_INPUT = (os.environ.get('CICO_QUERY_INPUT', '1') != '0'
             and os.environ.get('CICO_QUERY_OVERLAY', 'x') != '')


def input_dir(system, workload):
    return DOCS / SYSTEM_DIRS[system] / 'queries' / 'input' / workload


def input_file(path):
    """The input (edited) version of a docs baseline query file, or None."""
    if not USE_INPUT:
        return None
    try:
        rel = Path(path).resolve().relative_to(DOCS.resolve())
    except ValueError:
        return None
    if len(rel.parts) < 4 or rel.parts[1:3] != ('queries', 'baseline'):
        return None
    candidate = DOCS.joinpath(rel.parts[0], 'queries', 'input', *rel.parts[3:])
    return candidate if candidate.is_file() else None


def docs_file(path):
    """The docs baseline original of a (possibly input) query file."""
    parts = Path(path).parts
    if 'queries' in parts:
        i = parts.index('queries')
        if i + 1 < len(parts) and parts[i + 1] == 'input':
            return str(Path(*parts[:i + 1], 'baseline', *parts[i + 2:]))
    return str(path)


def query_files(workload, system, variant='baseline'):
    root = DOCS / SYSTEM_DIRS[system] / 'queries' / variant / workload
    files = sorted(p for p in root.rglob('*.cypher') if not SKIP.search(p.name))
    if variant == 'baseline':
        files = [input_file(p) or p for p in files]
    return [str(p) for p in files]


def query_name(path):
    p = Path(path)
    return p.parent.name if p.name in ('query.cypher', 'baseline.cypher') else p.stem


def is_write(text):
    body = re.sub(r'//[^\n]*|/\*.*?\*/', '', text, flags=re.S)
    return bool(re.search(r'\b(CREATE|MERGE|DELETE|SET|DROP|COPY|REMOVE)\b', body, re.I))


def _runner():
    sys.path.insert(0, str(DOCS / 'Kuzu/scripts/benchmark'))
    import run_workload  # noqa: E402  (docs' own parameter conversion)
    return run_workload


def _manifest_rows(name):
    path = DOCS / 'parameters' / name / 'experiment-benchmark.csv'
    rows = {}
    with open(path) as handle:
        for row in csv.DictReader(handle, delimiter='|'):
            rows.setdefault(row['query'], []).append(json.loads(row['parameters']))
    return rows


def samples(workload, path):
    """Number of manifest parameter samples for a query (1 without manifest)."""
    spec = WORKLOADS[workload]
    if not spec['manifest']:
        return 1
    rows = _manifest_rows(spec['manifest'])
    for key in _manifest_key(workload, query_name(path)):
        if key in rows:
            return len(rows[key])
    return 1


def _manifest_key(workload, name):
    if workload == 'ldbc-bi':
        m = re.search(r'bi-?(\d+)([a-z]?)', name)
        return [f'bi-{m[1]}{m[2]}', f'bi-{m[1]}a', f'bi-{m[1]}'] if m else []
    if workload == 'ldbc-ic':
        m = re.search(r'(\d+)$', name)
        return [f'interactive_{m[1]}'] if m else []
    if workload == 'finbench':
        m = re.match(r'(tcr|tsr)-(\d+)', name)
        if not m:
            return []
        number = 12 if name == 'tcr-13' else int(m[2])
        return [('complex_' if m[1] == 'tcr' else 'simple_') + str(number)]
    if workload == 'tpch':
        m = re.fullmatch(r'q(\d+)', name)
        return [f'tpch-{m[1]}'] if m else []
    return []


def parameters(workload, path, text, sample=0):
    """Python values for the parameters referenced by `text` (manifest row
    `sample`); every value of the row (and the runner defaults) when `text` is
    None."""
    spec = WORKLOADS[workload]
    if workload == 'tpch':
        return _tpch_parameters(path, text, sample)
    rw = _runner()
    values = dict(rw.default_params_for(spec['runner']))
    raw = None
    if spec['manifest']:
        rows = _manifest_rows(spec['manifest'])
        for key in _manifest_key(workload, query_name(path)):
            if key in rows:
                raw = rows[key][min(sample, len(rows[key]) - 1)]
                break
    if raw is not None:
        if workload == 'finbench':
            number = int(re.search(r'(\d+)$', _manifest_key(workload, query_name(path))[0])[1])
            ordered = [raw[k] for k in sorted(raw, key=lambda k: int(k.split('_')[1]))]
            try:
                values.update(rw.parse_finbench_row(number, ordered,
                                                    simple=query_name(path).startswith('tsr'))[0])
            except ValueError:  # the runner has no column mapping: keep its defaults
                pass
        elif workload == 'ldbc-ic':
            values.update(rw.parse_ic_row(list(raw), list(raw.values()))[0])
        else:
            for spec_key, value in raw.items():
                key, _, kind = spec_key.partition(':')
                values[key] = rw.coerce_value(value, kind or None, key)
    if text is None:
        return values
    used = set(re.findall(r'\$([A-Za-z_][A-Za-z0-9_]*)', text))
    return {k: v for k, v in values.items() if k in used}


def _tpch_parameters(path, text, sample=0):
    """TPC-H manifest row `sample` of the query (JSON values as given: dates
    stay strings, the queries cast them), with the runner's derived
    commentCore ('word1.*word2', NeuG/scripts/benchmark/run_tpch.py)."""
    rows = _manifest_rows(WORKLOADS['tpch']['manifest'])
    keys = _manifest_key('tpch', query_name(path))
    values = dict(rows[keys[0]][min(sample, len(rows[keys[0]]) - 1)]) if keys and keys[0] in rows else {}
    if 'commentCore' not in values and 'word1' in values:
        values['commentCore'] = f"{values['word1']}.*{values['word2']}"
    if text is None:
        return values
    used = set(re.findall(r'\$([A-Za-z_][A-Za-z0-9_]*)', text))
    return {k: v for k, v in values.items() if k in used}

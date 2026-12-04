from .base import Dialect


def cast_date_literal(self, type_name, text):
    """DATE literals as CAST(<string> AS DATE): the binder folds that into the
    DATE literal itself (how the queries spell dates), while date(<string>)
    stays a function call and would not reproduce the bound literal."""
    if type_name == 'DATE':
        return self.cast(self.string(text), 'DATE')
    return Dialect.temporal_literal(self, type_name, text)


class NeugDialect(Dialect):
    """NeuG Cypher: `(n:A:B)` is a label UNION, as in the binder."""
    name = 'neug'

    def coalesce(self, expression, default):
        # NeuG's function catalog has no COALESCE.
        return f'CASE WHEN {expression} IS NULL THEN {default} ELSE {expression} END'

    temporal_literal = cast_date_literal

    # NeuG binds start_node(r) / end_node(r) to STRUCT_EXTRACT(r, '_SRC' /
    # '_DST') (function/pattern/start_end_node_function.cpp), while `r._SRC`
    # is a reserved property: print the extraction as the call that binds to it.
    ENDPOINT_FUNCTIONS = {'_SRC': 'start_node', '_DST': 'end_node'}

    def function(self, name, args, e=None):
        if name == 'STRUCT_EXTRACT' and e:
            children = e.get('children') or []
            key = children[1] if len(children) == 2 else {}
            field = (key.get('value') or {}).get('text') if key.get('k') == 'LITERAL' else None
            if field in self.ENDPOINT_FUNCTIONS and str(children[0].get('type', '')).startswith('REL'):
                return f'{self.ENDPOINT_FUNCTIONS[field]}({args[0]})'
        return super().function(name, args, e)


class KuzuDialect(Dialect):
    """Kuzu shares NeuG's grammar family (NeuG's compiler derives from Kuzu):
    label unions `(n:A:B)`, `label(x)`, `CAST(x AS T)`.  Differences are
    confined to spellings overridden here."""
    name = 'kuzu'

    UNBOUNDED = 4294967295

    temporal_literal = cast_date_literal

    def function(self, name, args, e=None):
        if name == 'CONTAINS':
            from ..normalize import regex_contains_text
            text = regex_contains_text(self, args, e)
            if text is not None:
                return text
        return super().function(name, args, e)

    def special_expression(self, e, printer):
        # RewriterV4 replaces COUNT by SUM over stored counts and keeps the
        # COUNT's unique name. Kuzu's SUM over INT64 is INT128 (COUNT is
        # INT64), so cast it back -- only in the statement's last projection:
        # Kuzu rejects aggregating a WITH alias whose expression wraps an
        # aggregate ("nested aggregation"), and a later QueryPart (possibly
        # printed separately) may aggregate an intermediate one.
        if e.get('k') == 'AGGREGATE_FUNCTION' and e.get('function') == 'SUM' and \
                e.get('type') == 'INT64' and getattr(printer, 'in_last_part', False) and \
                str(e.get('uid', '')).lstrip('_0123456789').upper().startswith('COUNT'):
            inner = self.aggregate('SUM', [printer.expr(c) for c in e.get('children') or []],
                                   e.get('distinct', False))
            return self.cast(inner, 'INT64')
        return super().special_expression(e, printer)

    def var_length(self, lower, upper):
        # Kuzu rejects upper bounds above var_length_extend_max_depth (default
        # 30) and reads an open `*l..` as l..max.  The Kuzu frontend therefore
        # equates `*l..` with NeuG's unbounded walk; this is exact while no
        # path is longer than Kuzu's cap (e.g. LDBC reply trees).
        return f'*{lower}..' if upper == self.UNBOUNDED else f'*{lower}..{upper}'

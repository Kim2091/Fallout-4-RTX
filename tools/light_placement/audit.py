"""The status of every light source, as Markdown."""

import collections
import gzip
import os

import fixtures

NAMES = {fixtures.FIX: 'corrected', fixtures.SAME: 'already correct',
         fixtures.LEAVE: 'no fixture', fixtures.OPEN: 'unresolved'}
ORDER = (fixtures.FIX, fixtures.SAME, fixtures.LEAVE, fixtures.OPEN)
EFFECT_USERS = ('EXPL', 'PROJ', 'MGEF', 'HAZD', 'IPCT', 'SPEL')


def _short(path):
    return path[7:] if path.startswith('meshes/') else path


def _cell(v):
    return str(v).replace('|', '/').replace('\n', ' ')


def ligh_roles(inv, attached, refs):
    """One row per LIGH base: where it becomes a light, and the status there."""
    by_light = collections.defaultdict(collections.Counter)
    for a in attached:
        for key in a['lights']:
            by_light[key][a['status']] += 1
    by_ref = collections.defaultdict(collections.Counter)
    for r in refs.values():
        by_ref[r['base']][r['status']] += 1
    placed = collections.Counter(r[1] for r in inv['refs'])
    out = []
    for key, light in sorted(inv['ligh'].items()):
        users = sorted({t for t, _, _ in inv['used'].get(key, ())})
        here, there = by_light.get(key), by_ref.get(key)
        counts = collections.Counter(here or {}) + collections.Counter(there or {})
        if counts:
            status = next(s for s in ORDER if counts.get(s))
            why = ', '.join('%d %s' % (counts[s], NAMES[s]) for s in ORDER if counts.get(s))
            why = ('attach: ' if here else 'placed: ') + why
        elif any(u in EFFECT_USERS for u in users):
            status, why = fixtures.LEAVE, 'made by code for %s, never moved' % '/'.join(
                u for u in users if u in EFFECT_USERS)
        elif users:
            status, why = fixtures.LEAVE, 'named by %s only, so spawned by code with no model' % '/'.join(users)
        else:
            status, why = fixtures.LEAVE, 'no model, no placement and no user in the game'
        out.append((key, light, placed[key], status, why, users))
    return out


def write(path, inv, attached, refs, peaks, proof=None):
    roles = ligh_roles(inv, attached, refs)
    ac = collections.Counter(a['status'] for a in attached)
    rc = collections.Counter(r['status'] for r in refs.values())
    modeled = {k for k, x in inv['ligh'].items() if x['model']}
    out = ['# Light placement audit', '',
           'Written by tools/light_placement/generate.py from the records and models of: ' +
           ', '.join(inv['plugins']) + '.', '']
    if inv.get('damaged_archives'):
        out += ['Archives that could not be read in full: %s.' % ', '.join(inv['damaged_archives']), '']
    out += ['Every source has exactly one status:', '',
            '- corrected: its emitters are in src/fixture_lights_data.inc.',
            '- already correct: checked against the model and left as it is.',
            '- no fixture: left where the game has it.',
            '- unresolved: left where the game has it, with the reason.', '',
            '| Source | ' + ' | '.join(NAMES[s] for s in ORDER) + ' | total |', '|---|--:|--:|--:|--:|--:|',
            '| A. Lights that models make (attach points, addon nodes, stored lights) | ' +
            ' | '.join(str(ac[s]) for s in ORDER) + ' | %d |' % len(attached),
            '| B. Placed LIGH references without a model | ' +
            ' | '.join(str(rc[s]) for s in ORDER) + ' | %d |' % len(refs),
            '| C. LIGH bases, by what becomes of them | ' +
            ' | '.join(str(sum(r[3] == s for r in roles)) for s in ORDER) + ' | %d |' % len(roles), '',
            '%d placed references of LIGH bases with a model take the status of their model in table A.'
            % sum(1 for r in inv['refs'] if r[1] in modeled),
            'Table C repeats A and B per base, and adds the bases that only code spawns.', '']
    if proof:
        out += proof + ['']

    out += ['## A. Lights that models make', '',
            '| # | Status | Path | Model | Node | LIGH | R | Spot | Emitters | Moved | Flux x | Seen before > after '
            '| Geometry in game sphere | Reason or radiance rule |',
            '|--:|---|---|---|---|---|--:|---|---|--:|--:|---|--:|---|']
    key = lambda a: (ORDER.index(a['status']), a['host'], a['node'])
    for n, a in enumerate(sorted(attached, key=key), 1):
        fixed = a['status'] == fixtures.FIX
        kinds = ', '.join('%d %s' % (c, k) for k, c in sorted(a.get('kinds', {}).items())) if fixed else ''
        out.append('| %d | %s | %s | %s | %s | %s | %.0f | %s | %s | %s | %s | %s | %s | %s |' % (
            n, NAMES[a['status']], a['path'], _short(a['host']), _cell(a['node']),
            ', '.join(a['edids']), a['radius'], 'yes' if a['spot'] else '', kinds,
            '%.1f' % a['moved'] if fixed else '', '%.2f' % a['flux'] if fixed else '',
            '%.2f > %.2f' % (a['seen_before'], a['seen']) if 'seen' in a else '',
            a.get('before_inside', ''), _cell(a.get('balance', '') if fixed else a['why'])))

    out += ['', '## B. Placed references without a model', '', '### Offsets that repeat, by fixture', '',
            '| Fixture | Placements | Offsets from the glow, in the fixture\'s space | Not used because |',
            '|---|--:|---|---|']
    for p, v in sorted(peaks.items()):
        pts = '; '.join('(%.0f, %.0f, %.0f)' % tuple(x) for x in v['peaks']) or 'none'
        out.append('| %s | %d | %s | %s |' % (_short(p), v['count'], pts, _cell(v['why'])))

    out += ['', '### No fixture, by base and reason', '', '| Base | EDID | References | Reason |',
            '|---|---|--:|---|']
    groups = collections.Counter((r['base'], r['why']) for r in refs.values() if r['status'] == fixtures.LEAVE)
    for (base, why), count in sorted(groups.items()):
        out.append('| %s | %s | %d | %s |' % (_cell(base), inv['ligh'][base]['edid'], count, why))

    out += ['', '### Unresolved references', '', '| Reference | Base | Position | Reason |', '|---|---|---|---|']
    for ref, r in sorted(refs.items()):
        if r['status'] == fixtures.OPEN:
            out.append('| %s | %s | %.0f, %.0f, %.0f | %s |' % (
                (_cell(ref), inv['ligh'][r['base']]['edid']) + tuple(r['position']) + (_cell(r['why']),)))

    out += ['', '### Corrected references', '', '| Reference | Base | Position | Fixture | Emitters | Moved | Flux x |',
            '|---|---|---|---|--:|--:|--:|']
    for ref, r in sorted(refs.items()):
        if r['status'] == fixtures.FIX:
            models = sorted({x['model'].rsplit('/', 1)[-1][:-4] for x in r['links']})
            out.append('| %s | %s | %.0f, %.0f, %.0f | %s | %d | %.1f | %.2f |' % (
                (_cell(ref), inv['ligh'][r['base']]['edid']) + tuple(r['position']) +
                (', '.join(models), r['count'], r['moved'], r['flux'])))

    out += ['', '## C. Every LIGH base', '', '| Base | EDID | Model | Placed | Status | Why | Named by |',
            '|---|---|---|--:|---|---|---|']
    for key_, light, count, status, why, users in roles:
        out.append('| %s | %s | %s | %d | %s | %s | %s |' % (
            _cell(key_), light['edid'], _short(light['model']), count, NAMES[status], _cell(why),
            ', '.join(users)))
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(out) + '\n')

    # Each placed reference on its own line, for the rows that the tables group.
    each = os.path.splitext(path)[0] + '-refs.tsv.gz'
    with gzip.open(each, 'wt', encoding='utf-8', newline='\n') as f:
        f.write('reference\tbase\tedid\tstatus\tx\ty\tz\treason\n')
        for ref, r in sorted(refs.items()):
            f.write('%s\t%s\t%s\t%s\t%.1f\t%.1f\t%.1f\t%s\n' % (
                (ref, r['base'], inv['ligh'][r['base']]['edid'], NAMES[r['status']]) + tuple(r['position']) +
                (r['why'],)))

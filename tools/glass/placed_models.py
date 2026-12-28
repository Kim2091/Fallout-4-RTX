"""Placement counts per model over Fallout4.esm + the six DLC masters. Writes placed.pkl."""
from common import *
import pickle, collections, struct, time
t = time.time()
MASTERS = ['fallout4.esm', 'dlcrobot.esm', 'dlcworkshop01.esm', 'dlccoast.esm', 'dlcworkshop02.esm',
           'dlcworkshop03.esm', 'dlcnukaworld.esm']
plugins = [p for p in gd.official_plugins(DATA) if os.path.basename(p).lower() in MASTERS]
records, worlds = {}, {}
for p in plugins:
    gd.load_records(p, records, worlds)
base_models, base_info, cells = {}, {}, {}
refs = collections.Counter(); ref_cells = collections.defaultdict(collections.Counter)
for key, r in records.items():
    if r.type in ('REFR', 'ACHR'):
        for tag, v in r.subs():
            if tag == 'NAME' and len(v) == 4:
                b = r.form(struct.unpack('<I', v)[0])
                refs[b] += 1
                ref_cells[b][r.cell] += 1
                break
        continue
    edid, models = '', []
    for tag, v in r.subs():
        if tag == 'EDID':
            edid = gd.zstring(v)
        elif tag in ('MODL', 'MOD2', 'MOD3', 'MOD4', 'MOD5', 'NAM1', 'DMDL'):
            s = gd.zstring(v)
            if s.lower().endswith('.nif') and s.isprintable():
                models.append(gd.normalize(s, 'meshes/'))
    if r.type == 'CELL':
        cells[key] = edid
    if r.type == 'WRLD':
        cells[key] = edid
    if models:
        base_models[key] = sorted(set(models))
        base_info[key] = (r.type, edid)
model_refs = collections.Counter(); model_cells = collections.defaultdict(collections.Counter)
model_bases = collections.defaultdict(list)
for b, ms in base_models.items():
    for m in ms:
        model_bases[m].append(base_info[b])
        model_refs[m] += refs.get(b, 0)
        for c, n in ref_cells.get(b, {}).items():
            model_cells[m][c] += n
pickle.dump(dict(model_refs=model_refs, model_cells={k: dict(v) for k, v in model_cells.items()},
                 model_bases=dict(model_bases), cells=cells, worlds=worlds,
                 total_refs=sum(refs.values())), open(OUT + '/placed.pkl', 'wb'))
print('records', len(records), 'refs', sum(refs.values()), 'models with bases', len(model_bases),
      'placed models', sum(1 for v in model_refs.values() if v), 'sec', time.time() - t)

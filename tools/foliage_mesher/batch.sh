#!/bin/sh
# Full batch: extract every NIF in nif_list.txt, generate, and fill staging/MeshOverrides
# (copy that folder to <Fallout 4>\Data\FO4Remix\MeshOverrides).
DATA="${DATA:-C:/Games/Fallout 4/Data}"
BLENDER="${BLENDER:-/c/Program Files/Blender Foundation/Blender 5.2/blender.exe}"
cd "$(dirname "$0")"
[ -n "$SKIP_EXTRACT" ] || python extract.py "$DATA" out @nif_list.txt > extract.log
DIRS=$(python -c "import os; print(' '.join('out/'+os.path.splitext(l.strip().replace(chr(92),'/').split('/')[-1])[0] for l in open('nif_list.txt') if l.strip() and not l.startswith('#')))")
rm -rf staging/MeshOverrides
"$BLENDER" -b --factory-startup --python generate.py -- $DIRS --no-render --staging staging/MeshOverrides "$@" 2>&1 | grep -E "^STATS|^SKIP|Traceback|Error" > batch.log
echo "generated $(grep -c ^STATS batch.log), skipped $(grep -c ^SKIP batch.log); see batch.log and staging/MeshOverrides/manifest.json"

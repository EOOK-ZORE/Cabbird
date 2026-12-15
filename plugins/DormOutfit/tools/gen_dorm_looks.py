"""Generate assets/dorm-looks.json: hero config id -> unit of the hero's default dorm pajama.

Usage: python -I tools/gen_dorm_looks.py <AzurPromiliaData/JP/tables> assets/dorm-looks.json

Reads home_dorm_scene.json (heroId, heroDefaultPajamaSpawnerId), world_spawner.json (id -> resourceId)
and unit.json (keeps only units that exist). Heroes without a dorm scene row are left out.
"""
import json
import sys
from pathlib import Path

tables, output = Path(sys.argv[1]), Path(sys.argv[2])
rows = lambda name: json.loads((tables / name).read_text(encoding="utf-8"))["rows"]
spawners = {r["id"]: r["resourceId"] for r in rows("world_spawner.json")}
units = {r["id"] for r in rows("unit.json")}
looks = {}
for scene in rows("home_dorm_scene.json"):
    unit = spawners.get(scene["heroDefaultPajamaSpawnerId"])
    if unit in units:
        looks[str(scene["heroId"])] = unit
output.write_text(json.dumps(dict(sorted(looks.items())), indent=1) + "\n", encoding="utf-8", newline="\n")
print(len(looks), "heroes")

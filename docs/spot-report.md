# Spot report

[Back to the docs index](README.md)

`SpawnControl.ExportSpots` writes where creatures keep ending up under the map, for map makers and their tools.
It works on ASA and ASE, from the console or RCON.

Each confirmed under-mesh removal since the plugin loaded is kept (the newest 3000), with its class, position,
what the ground trace found below it, the spawn zone it came from (when the zone was traced) and the time.
The export groups them into spots the same way as repeat spots in `List verbose`: points within 10
foundations of a seed, at least 3 removals per spot. Unlike repeat spots, spots that a block area already
covers are kept, so the evidence behind every auto area is in the report.

Nothing is written until the command runs. Each run overwrites the previous report.

## Files

Both go to the SharedConfig folder, named after the map section (or after the map when the server uses
`Default`, so servers sharing `Default` don't overwrite each other's report):

- `<Section>.spots.json`: everything below, for tools.
- `<Section>.spots.csv`: one row per spot, for a spreadsheet.

The command needs a SharedConfig folder. Under-mesh removals need `UnderMesh` with `Remove`; without them the
report is empty. Zones are traced while `UnderMesh.StopZones` is on (the default). `TraceGround` adds the
ground readings.

## JSON format

Coordinates and distances are Unreal units (1 foundation = 300). Times are UTC, ISO 8601, e.g.
`2026-12-08T22:09:05Z`.

```json
{
  "schema": 1,
  "map": "TheIsland",
  "section": "TestServer",
  "generated": "2026-12-08T22:09:05Z",
  "units": "Unreal units; 1 foundation = 300",
  "spot_reach_foundations": 10,
  "spot_min_removals": 3,
  "removals": 214,
  "removals_in_spots": 180,
  "removals_kept": 3000,
  "first_removal": "2026-12-08T18:02:11Z",
  "last_removal": "2026-12-08T22:07:40Z",
  "spots": [
    {
      "id": "38_270_-22",
      "location": [37844, 270318, -22406],
      "radius_foundations": 10,
      "removals": 12,
      "classes": [ { "class": "SpiderS_Character_BP_C", "path": "/Game/...SpiderS_Character_BP_C", "count": 12 } ],
      "ground": { "near": 2, "far": 7, "none": 3, "not_traced": 0, "nearest_below": 140, "farthest_below": 2210 },
      "zones": [ { "zone": "NPCZoneManager_UAID_...", "count": 11 } ],
      "zone_not_traced": 1,
      "first_seen": "2026-12-08T18:10:02Z",
      "last_seen": "2026-12-08T21:55:47Z",
      "block_area": "Auto 1 SpiderS_Character_BP_C",
      "block_area_auto": true
    }
  ],
  "block_areas": [
    { "name": "Auto 1 SpiderS_Character_BP_C", "location": [37844, 270318, -22406], "radius_foundations": 10,
      "auto": true, "removals_inside": 12 }
  ]
}
```

| Field | Meaning |
|---|---|
| `schema` | Format version. It goes up when a field changes meaning or is removed; new fields alone keep it. |
| `removals`, `removals_in_spots` | Removals kept since load, and how many of them belong to a spot. |
| `removals_kept` | The most removals kept; older ones drop off first. |
| `spots[].id` | The centre rounded to 1000 units. Usually the same across exports, but match spots between exports by distance. |
| `spots[].location`, `radius_foundations` | Average position of the removals, and a radius covering all of them with a margin. |
| `spots[].classes` | Classes removed there, most first, with the class path. |
| `spots[].ground` | Ground trace per removal: `near` = ground within 1 foundation below (standing on something), `far` = ground farther below, `none` = no ground within 100 foundations (out of the world or deep in rock), `not_traced` = no trace done. `nearest_below` and `farthest_below` are the distances found, or `null`. |
| `spots[].zones`, `zone_not_traced` | The spawn zones the removed creatures came from, most first, by object name, and how many could not be traced. |
| `spots[].block_area` | The block area covering the spot's centre, or `null`; `block_area_auto` says whether AutoBlockRepeats made it. |
| `block_areas` | Every block area of the section, manual and auto, with how many kept removals lie inside. An area with none since load was carried over from earlier runs. |

## CSV columns

`id, x, y, z, radius_foundations, removals, classes, ground_near, ground_far, ground_none, ground_not_traced,
zones, zone_not_traced, first_seen, last_seen, block_area`. Classes and zones are `Name:count` pairs separated
by `; `. Block areas are only in the JSON.

## Reading a spot

- **Mostly `none`:** creatures fall out of the world there or spawn deep inside rock: a hole in the
  collision, or a spawn volume reaching into the terrain.
- **Mostly `near` or `far`:** creatures stand on something while the game's test says they are under the
  mesh, often under an overhang, a ledge or foliage. Check the spot in game with `SpawnControl.MeshHere`.
- **One zone for most removals:** that zone's spawn volume is the likely cause; changing the volume fixes
  the source rather than blocking the area.
- **A spot with a block area and recent `last_seen`:** creatures still end up there despite the block area,
  for example from a zone outside it.

Zone names and positions belong to the game build the report was made on. A map update can rename zones or
move geometry, so re-export after one.

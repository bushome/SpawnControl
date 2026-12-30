```
 _____                            _____             _             _
/  ___|                          /  __ \           | |           | |                   __
\ `--. _ __   __ ___      ___ __ | /  \/ ___  _ __ | |_ _ __ ___ | |                  / _)
 `--. \ '_ \ / _` \ \ /\ / / '_ \| |    / _ \| '_ \| __| '__/ _ \| |         _.----._/ /
/\__/ / |_) | (_| |\ V  V /| | | | \__/\ (_) | | | | |_| | | (_) | |        /         /
\____/| .__/ \__,_| \_/\_/ |_| |_|\____/\___/|_| |_|\__|_|  \___/|_|     __/ (  | (  |
      | |                                                               /__.-'|_|--|_|
      |_|
```
Server plugin that keeps wild creature populations in check, per map: classes that never spawn, a maximum
count per class, shared maximums for groups of classes, and caps on clumps and creatures spawned inside one
another. It finds creatures stuck under or inside the map with the game's own test and stops the spawn points
that keep producing them. Only wild creatures are touched: tamed and player-owned creatures, and creatures
that belong to a mission or outpost, are left alone. Removals are spread out a few per second, farthest from
players first, so a large cull never lands in one server tick, and spawn zones are steered away from classes
that are already full instead of feeding the removal queue.

On ASA it can also switch disabled spawn zones back on and spawn creatures where a map's own zones never do.

Status: running on a live ASA cluster and in first deployment on an ASE cluster.

**Documentation:** [`docs/`](docs/README.md) covers how it works, every setting, the commands and how to tune
a map. [`tools/Make-Limits.ps1`](tools/Make-Limits.ps1) turns a `ListDinos` survey into `Limit` entries.

**Last maintenance release before the server API's fmt/spdlog update.** Version 1.4 works on every API version and
fork that uses the old spdlog 0.16 / fmt 4.1, and stays available under Releases. The updated API is planned to keep
loading plugins built for the old one. Once the next version of this plugin is out, 1.4 is marked as deprecated and
gets no more patches.

| Folder | Game | Server API (submodule) | Map section picked by |
|---|---|---|---|
| [`ASA`](ASA/README.md) | ARK: Survival Ascended | [AsaApi](https://github.com/bushome/AsaApi) at `ASA/extern/AsaApi` | `-SpawnControlMap=`, `-ServerKey=` or map name (`_WP` optional) |
| [`ASE`](ASE/README.md) | ARK: Survival Evolved | [AseApi, Aquatica build](https://github.com/bushome/AseApi-Aquatica) at `ASE/extern/AseApi` | `-SpawnControlMap=`, `-ServerKey=` or map name |

Each folder is a self-contained Visual Studio solution. Clone with submodules:

```
git clone --recurse-submodules https://github.com/bushome/SpawnControl.git
```

or, in an existing clone:

```
git submodule update --init --recursive
```

Both builds share the rule logic (`src/SpawnLogic.h`). The shipped configs use each game's Shiny mod path
in `Protect.Buffs`. Build and install steps are in each folder's README. See
[ASA and ASE differences](docs/asa-vs-ase.md) for what each build supports.

## Version 1.4

[Download](https://github.com/bushome/SpawnControl/releases/tag/v1.4). ASA and ASE. Existing configs and databases keep working.

- Creatures a player has knocked out or is taming are no longer removed for being over a limit. Blocked classes and confirmed under-mesh creatures still are.
- Creatures already waiting for removal count as gone, so a long queue no longer takes a class far below its limit. Creatures that appear during a count are not counted twice.
- ASA: `SpawnPoints` load a class again when the game has unloaded it (possible crash).
- Zones taken off a `DisableZones` list are switched on again at the next reload.
- An unreadable `<Map>.auto.json` is kept as `.broken` instead of being overwritten.
- Zones and classes the game has removed are forgotten (possible crash).

## Development

Developed with AI assistance (Claude Opus 5.5 and Codex GPT 6.2 Sol). Every change was reviewed and tested on a dedicated test server
before going live.
Work from 2026-12-21 onward uses Claude Opus 5.6 in place of Opus 5.5.

Coding conventions and the review and testing process: [bushome/standards](https://github.com/bushome/standards).

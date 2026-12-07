# port-rutabaga-v27

Documentation for porting the rutabaga v3 vendor feature set onto this tree
(`rutabaga-27.0.0`). It lives here, beside the code it describes, so a code
change and its record land in the same commit.

| file | what it is |
|---|---|
| `PLAN.md` | the task list: P0–P7, each with its gate. Living. |
| `LOG.md` | one entry per landed item: commit, build, what the gate measured. Append-only. |
| `HANDOFF.md` | current state, artifact hashes, what is settled and what is still a guess. |
| `RE-NOTES.md` | reverse-engineering notes on the vendor `.so`. |
| `P5-CMAT-SEMANTICS.md` | P5 cooperative-matrix semantics decoded from the vendor binary. |
| `P6-MESH-DECODE.md` | P6 mesh/AQE decode: the layout, the tables, the packet, the lowering. |
| `P6-DRAW-BEGIN.md` | P6 draw-path half: `tu_mesh_draw_begin`/`_end` decoded. |

Paths written `Adreno-Tools-Drivers/...` refer to that repository, not this
tree. It holds the things that describe how the driver is shipped and measured
rather than how the tree works:

- `patches/` — the Android/A8xx patch set applied by `build_turnip.sh`;
- `build_turnip.sh` — the packaging script;
- `docs/bin/` — the driver builds the decode was taken from (not tracked);
- `docs/dis/` — `llvm-nm`/`llvm-objdump` dumps regenerated from those builds;
- `docs/10-drivers.md` … `docs/80-stage1-chunk-size.md`, `docs/study/` — vendor
  binary identity, the measurement harness, and the VMA-ceiling work;
- `docs/60-port-plan.md` — the frozen rationale this plan was ordered by.

Provenance: these files were copied verbatim from
`Adreno-Tools-Drivers` at `79b3da9` (2026-12-07). The ADT history before that
point is the only record of how the decode was arrived at.

A note on the commit hashes quoted in these files: they are from before this
branch's history was folded into eleven commits. `HISTORY.md` maps each one to
the commit that now carries it.

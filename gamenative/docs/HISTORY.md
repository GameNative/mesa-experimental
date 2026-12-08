# How this branch's history was folded

The 40 commits behind this branch were folded into eleven, one per item, on
2026-12-07. The documents in `port-rutabaga-v27/` quote the pre-squash hashes,
because that is what the work was recorded against; this table maps each to the
commit that now carries it. Pre-squash history is preserved on
`backup/rutabaga-27.0.0-pre-squash`.

The two doc-only commits from before the fold (`90b57252a54`, `574b6febf90`) do
not appear below: each document now lands with the item it describes, so
`PLAN.md`, `LOG.md` and `README.md` arrive with the first commit and grow from
there, and `HANDOFF.md`, `HISTORY.md` and the state notes arrive with the last.

| pre-squash | now | commit |
|---|---|---|
| `d1f71b3132e` `b3fad00f0b7` `698e7201f45` | `f18d0e67f82` | build: in-tree ignores, and the NDK r29 android fixes |
| `6c793fdf5b8` | `eaab1a1ff8a` | tu/kgsl: use native KGSL timelines for timeline semaphores |
| `087bfb77dc5` `ee6f43641be` | `bea2d31a0d3` | build: in-tree aarch64 build script, and the A8xx KGSL chip ids we ship for |
| `2e2b6230797` | `1fc572591fd` | tu: implement VK_KHR_copy_memory_indirect |
| `7c3fa6231b1` | `ae572d33ec7` | ir3: lower barycentric coordinates at an offset |
| `eb4722fdab7` `256c7855a2d` `36448fd2091` `a643dd5de69` `95db2ce5b70` `5bbe3032773` `ce5bfc8ce55` `b9b32ce7b71` `dfce14bfbf4` `49c3bb391e3` `9ccf5ba2cff` | `dc10491c6a3` | tu: cooperative matrix through NIR, 16 intrinsics |
| `ecd5f27636b` `8cbfb8ead17` | `506abbe0c4b` | tu: run the cooperative-matrix lowering, and advertise behind TU_COOPMAT |
| `8992e1d37a1` `6ddd1cde8b3` `a7acdde32aa` | `6cab27536fe` | tu: mesh layout struct, AQE buffer, dispatch packet and draw entry points |
| `c9939dd2fd6` `b236a7ac948` `d12f40edd12` `5125ae38162` `e677215d4bc` `cd67d157ce6` `f6564ea1131` `6cc0c83df24` `94e024611a5` | `446a25da1e0` | tu: mesh output tables, region chain and tu_nir_prepare_mesh |
| `5475ebb4875` `aa377cbfd13` `dc541e1394a` `c12301bb8bd` | `97525f68583` | tu: accept a mesh pipeline, bind its program, and emit the draw state |
| `fc2efd5abfc` `069613d245b` `d912511d5de` | this commit | tu/kgsl: three fixes from the device, and native timelines opt-in |

## Second fold: the P6 device fixes

The eleven commits after the first fold were themselves folded, into five, when
the P6 device work was grouped by subject: the test harness, three separate
driver defects, and the record. The table above still resolves pre-squash
hashes; this one resolves the first fold's P6-fix commits to the second.

| first fold | now | commit |
|---|---|---|
| `1cfc2809315` | `34a9d8def24` | gamenative/tests: a mesh smoke test that drives the driver directly |
| `1cfc2809315` (src half) | `174cd582c14` | tu: survive a graphics pipeline that has no vertex stage |
| `4b87c5f801d` | `e83eb918e2b` | tu: give the mesh draw-end VB re-arm its packet header |
| `1cdf11329e6` `a005d632dd6` (src half) | `cf1f8663418` | tu: read the mesh output usage from the masks, not from variables |
| `6daf2b146af` `a83cf2d6247` `a005d632dd6` `479e665fb3c` `7439c24c4e7` `8015a1c995e` `3eceb8068a4` `f6320fba7f2` | this commit | gamenative/docs: what the first device sessions of P6 established |

The tree is byte-identical to the pre-fold tip (`f6320fba7f2`), and each of the
five builds with zero warnings.

## Third fold: the P5 validation, and the P6 record

Fourteen commits were folded into four on 2026-12-09: the P6 AQE record, the
baseline and extension diff, P5's validation, and the device verification that
closed the session. Grouping is by item rather than by date, so the commits are
ordered P6, P0.2, P5, verification — which is also the order in which their
files were last touched, so no commit has to be resolved against a later one.

`LOG.md` lands in the last commit as a single block. It is append-only and
chronological, and splitting it by item would put later entries above earlier
ones; the price is that the three earlier commits carry code and its reasoning
apart.

| before | now | commit |
|---|---|---|
| `0cfc6b96821` `4c7191f1d83` `9ae3a23e551` `92f6134cd3d` `3147772e33e` `4f7193352b1` | `0090246ebe8` | tu: publish the AQE staging regions, and the two hypotheses the device killed |
| `a09e65e2217` `1f018ea8dad` | `c61a2c5fe2b` | gamenative/docs: the baseline, and what the vendor actually advertises |
| `f0f082092ad` `d22f8277483` `9a3a1a01d0a` `4ee876d37a2` | `3848a2df51a` | tu: P5's cooperative-matrix lowering, validated against a CPU reference |
| `589542194ec` `c94f9cf6518` | `eec1e614d87` | gamenative/docs: device verification on the folded tip, and the session log |

The tree is byte-identical to the pre-fold tip (`c94f9cf6518`), preserved on
`backup/rutabaga-27.0.0-pre-fold3`. The `src/` tree of the first commit equals
`4f7193352b1`'s and that of the third equals the tip's, so the two commits that
carry driver code are the two states that were built and run on the device; the
second adds no C++ at all.

## Fourth fold: P4

P4 landed as one commit (`8550a7ebc41`): the lowering, the advertisement, the
refusal and the harness arrived together because they were validated together,
and separating the refusal from the advertisement would leave a commit that
advertises an extension it crashes on.

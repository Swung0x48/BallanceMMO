# Physics snapshots in rollback

The physics manager owns the solver record. See
`physics_RT/docs/physics-snapshots.md` for the binary layout, preflight,
restore order and limitations. Use the physics_RT and IVP revisions in
`cmake/headless/inputs.txt` together.

## Calling the engine

The headless backend and the plugin's `savestate_get` and `savestate_set`
call `CKIpionManager::CaptureSnapshot` and `RestoreSnapshot`. They pass the
byte vector directly. No script slot is reserved for rollback. The bridge
keeps its buffer sizes, transfer flags, name lists and error reporting.
SimTool reads the same records through the functions in
`PhysicsSnapshotState.h`. Use `--snapshot-block-check` with a game root to
exercise the three registered blocks on a falling ball.

## What the host decides

The host selects the frame boundary, stores the input journal and chooses
anchors, strictness and fallback. It owns the movement policy, ball ordering,
births, controller aliases, transient input callbacks, replay scope and
collision filter rules. The manager records the active filter's group flags.
The host rebuilds script state and missing bodies before restoring the solver.
For a transfer it supplies a name mapping and exclusions. A failed apply can
require a new world even if the engine repaired enough links to continue.

## Bodies born during replay

**Bodies born inside the window, re-created (2026-10-22, plan doc 9).** Parking
was exact in value and wrong in order: the 20:12 and 50:48 arena arms came out
of every rewind with their blobs equal to the control's in every field but the
overlap-tree layout (two extra nodes from the first rewind that spanned births),
the unit indices and the cache reuse index, and the plate row then drifted by
ulps in the floor's hull entries a few live ticks after any rewind through it,
while the 7:5 arm, whose rewinds left the tree identical, stayed exact.  A
recheck after the birth tick's step files the body in the tree, in a unit and
in a cache slot at a different moment and by a different path than the live
Physicalize did, and IVP's order is part of the arithmetic in a pile.  So,
when the caller installs `rollback_world::destroy_body` and `recreate_body`
(the headless client and the retail mod do; the SimTool scenes have no birth
inside a window), a body born inside the window is destroyed BEFORE the blob
is applied - the blob then meets exactly the object set it recorded and parks
nothing - and made again at the start of its birth tick, before that tick's
scripts and step, with the recipe, collision group and entity matrix its
Physicalize used: engine change #19 keeps `CKIpionManager::m_CurrentCreate`
pointing at the creation arguments while the body is made, the bridge's
object listener writes them into the event log as a `recipe` line at every
creation, the headless client keeps those by tick (`local_births_`), the retail
mod keeps BML's `OnPhysicalize` parameters the same way.  After the birth
tick's step the body is expected bit-identical to its birth record
(`births_recreated_exact`); a difference is counted (`birth_recreate_mismatches`)
and corrected as the parked path corrected it.  A body with no recipe (born
before the session's log started) is parked as before
(`birth_recreate_failures`).  The event log is muted around both operations:
they are not lifetime changes of the body the records describe.
Measured (20:12 arm, 46 births inside windows): 45 came back bit-identical
after their birth tick's step - the one that did not had been moved by its own
script in the same frame after the Physicalize.  But a body's joints and force
controllers are made by module scripts that were activated inside the window
and are kept live rather than re-run (bridge API v14), so they went with the
destroyed body and the plate row fell off its joints.  Re-creation is therefore
the `--recreate-births` A/B, not the default.

The default keeps the body parked and fixes what it can of the ORDER:
`birth_order` applies a tick's births in the live creation order (the tree
takes its layout from insertion order), and `birth_tick_of` lets a body the
blob does not know AND the records do not track - a fixed part of a module,
born inside the window - wait out of the tree until its birth tick instead of
being rechecked in at the anchor (that was the two extra overlap nodes, from
the first rewind that spanned the pusher's rail and filler).  With these the
overlap tree is identical to the control's at every compared tick, the 7:5
arm stays at one body off (the swing), and the cache reuse index and the unit
numbering still differ.  `insert_birth` - the parked body put where its
Physicalize made it at the start of its birth tick, before that tick's scripts
and step, with the recheck (bridge API v19 `set_body_matrix`: the entity's
matrix set, the pose derived from it as the creation derives it, a beam at
rest, awake or frozen as the Physicalize left it) - is an A/B
(`--insert-births`): a beam normalizes the quaternion where the creation does
not, so most insertions miss their birth record in the last bit and fall back
to the re-pose, a second recheck after the step, and the 7:5 arm came out off
on six bodies with it.  The plate row still drifts after a deep rewind through
it: `--savestate-diff --ignore-ov --ignore-order` puts the first physical
difference in the hull entries of the plates' mindists, the collision state a
recheck creates at a different moment than the creation.  The end of this
road is plan doc 10, built 2026-10-22 (plan doc 11-12): the sector activation
is re-issued inside the replay at its recorded tick, every selected script is
restored (the manager among them, its in-flight delayed links and the joint
blocks' handle presence in the record, three data-array cells with them), the
window-born mechanism bodies are destroyed at the restore with their entities
put back at the matrix the Physicalize found (the local one under a parent),
and the replayed module scripts make them again with their joints and forces.
Result: the 50:48, 20:12 and 7:5 arms are EXACT against the control on all 53
bodies (49/46/50 births made again, all bit-identical after their birth step);
the parking path remains as the A/B (`--park-births`).

## Rollback binding

* `rollback_world::get_savestate` / `set_savestate(blob, contacts_dropped)`;
  `tick_state::savestate`; `restore_and_replay` takes the savestate path
  (clock + teardown + rebuild) when the anchor has one and a replay will
  follow, then writes snapshot rows on top with the existing beam path; a
  covered body named in `contacts_dropped` still gets its contacts from our
  own record (`restore::recontact`); the old per-body path stays for records
  without a savestate and as an A/B (`--no-savestate` on the headless client,
  `set_exact_restore(false)` on the engine). Stats: `savestates_restored`,
  `savestate_failures` (refused blobs), `savestate_capture_failures`; and the
  wall time of the paths, `restore_us` / `replay_us` / `rewind_us_max` /
  `capture_us` / `capture_us_max` (the headless status line's `t_rest`,
  `t_rep`, `t_max`, `t_cap` in ms: measured 0.8-1.3 ms per restore, 0.8-1.3 ms
  per re-simulated tick, 0.8-0.95 ms per tick captured, on the four-client
  arena at 150 ms).
* One binding of the engine's hooks for every user of the engine:
  `session/rollback_binding.hpp` (`bind_rollback_world<Backend>`) binds body,
  extra, clock, contact, navigation, savestate and script-replay hooks plus
  the replayed tick's step (the scripts' frame, then one physics step) over a
  backend with physics_view's method names - `physics/physics_direct.hpp`
  (in process, calls the physics manager) for the
  headless client and the SimTool, the retail mod's `physics_view` (the
  plugin's C API) for the mod.  Everything that differs between the users -
  the headless client's deferred births, traces and `--replay-scripts`, the
  mod's pause-menu input mute, logger and journal - comes in as
  `rollback_binding_options`; `grep "world\.set_body = "` hits the binding
  alone (`docs/rollback-core-unification-plan.md`).  The plugin ABI is unchanged.

## Verification

Compare complete solver records at the restored frame and after each
replayed step. This checks continuation for the selected scenes and inputs.
The tests below also exercise the separate script and session policies.

### SimTool `--savestate-check` (BallanceMMOSimTool, physics only)

One process, two passes over the same scene:

1. **Straight pass**: load the scene, step `N` physics ticks with
   `bmmo::physics::step_physics` (no scripts: a pure physics proof; the
   frame mode below covers the scripts), and keep the blob `B[t]` of every
   tick (or every tick up to a memory cap, then every k-th plus every
   anchor the schedule will use) and the world hash `H[t]`.
2. **Rollback pass**, `R` rounds from a seeded schedule of (anchor, depth)
   pairs covering depths 1..48 and anchors over the whole run, chained: the
   world is wherever the previous round left it when the next restore runs,
   which is the real-world case (the live world has moved on with another
   history).  Each round: `set_savestate(B[a])` (strict), then
   - **restore identity**: capture again and compare with `B[a]` byte for
     byte (a mismatch here is a rebuild bug - list order, a field the
     constructor set that the restore did not overwrite - and shows before
     any physics runs);
   - **replay identity**: step `d` ticks and compare the blob with
     `B[a + d]` (and `H[a + d]` and `describe_cores_exact` as independent
     witnesses).
   The first failure is reported with `physics_rt::DiffSnapshot` (record kind, object,
   field, both values in hex) and the round's (anchor, depth), then the tool
   exits non-zero.  `--savestate-check` prints a one-line summary per round
   on `--verbose` and a final `PASS rounds=R` / `FAIL` line.

Scenes (each is an existing SimTool scene switch; the mode composes with
them): `--level 13` arena with `--spawn-test 4` (four balls born at one
point - the coincident spawn), `--drop` of the prop balls onto a bay,
`--activate` of a sector (mechanisms, hinges, the plate row of
`P_Modul_29`), Level 8 (`P_Modul_30_Wippe` see-saw), Level 3 (`Dreharme`),
a level with a floating/buoyancy phantom if one exists, plus
`--explode wood AT` (bodies created and destroyed inside the run - a
restore across births; the mode must document whether those rounds are in
or out of scope and why).

Schedule knobs: `--rounds R --max-depth D --seed S --ticks N`, and
`--savestate-every k` for the memory cap.  Depth 0 rounds are included (a
pure restore on the state the world is already in) and depths beyond the
rollback's `max_resim_ticks` are not needed.

### Frame mode (`--savestate-check --frames`)

Same, but the straight pass steps whole engine frames and also keeps the
script-replay bytes (`game/script_replay.hpp`), and a round is the rollback
engine's own `rewind_to` with `set_replay_scripts(true)`: the scripts
restored at the anchor the way the rollback does, then every replayed tick
re-stepped the way the headless client re-steps - the selected mechanism
scripts' frame (`script_replay::execute_frame`), the world's PreSimulate
pass, one physics step - never a whole frame, whose other scripts
(Gameplay_*, the checkpoints) are not rewound and would run on from where the
live run left them.  So a frame-mode mismatch is a defect of the recipe the
client uses.  This is the integration check for the mechanism levels.  Not
covered here: a body born inside the window (the harness sets every event up
before it); the arena journals cover that case, and it is where the
movable-list and recheck gaps above were found.

In every mode the check drives the real engine: the straight pass records each
tick with `rollback_engine::record` through the shared binding
(`session/rollback_binding.hpp`), a round is `rewind_to(anchor,
anchor+depth)`, the restored world is captured in the binding's
`before_replayed_tick` hook for the restore-identity check and every replayed
step's blob in a wrapped `step` for the replay-identity check;
`--legacy-restore` is `set_exact_restore(false)`, the engine's own per-body
path, so the negative control is the production code with the savestate
switched off and nothing in the tool re-implements a restore.

Two clients' records can be compared field by field as well:
`BallanceMMOSessionClient --dump-savestate A B DIR` writes the record's blob of
every tick in [A, B] as `<t>.sav` (again after a rewind re-recorded it), and
beside it the mechanism scripts' state of that tick as `<t>.scr`;
`BallanceMMOSimTool --savestate-diff DIR1/<t>.sav DIR2/<t>.sav` prints the
first field that differs (`--savestate-describe FILE` prints a blob whole),
the environment identity excepted.  That is how an arena journal's position
drift is traced to the engine field behind it.  The scripts' side of the same
question - where two runs' SCRIPT states part, which neither a journal nor a
blob diff shows - is `--compare-scripts DIR`: at every tick for which DIR holds
another run's `<t>.scr`, this run captures its own scripts and logs every
change of the first difference by script, block and field (the harness runs
the control with `--dump-savestate` and the arm with `--compare-scripts
../../../control/sector1/client0/savestates`; the control compares itself with
its own files and stays quiet).  A replayed record (a rewind re-records the
ticks it replayed, and re-dumps them) is labelled so in the log: a script
activated inside the window keeps its live state there by design, so those
lines are read apart from the live records'.  `--savestate-diff A B --ignore-ov`
leaves the overlap tree out of the comparison (two runs that inserted a body at
different moments keep different tree layouts for good; the question is what
else differs), `--describe-script NAME` prints a root script's graph - blocks
with prototype, id and flags, links with their activation delay, every
parameter with its value - the way to read what a script mismatch names, and
the headless client's `--trace-restore` logs the PreSimulate callback queue
(class, behavior, script, target, body or not) before and after every forced
rewind.

### `BallanceMMOMessageTests` (rollback_engine_test.cpp)

The engine's savestate path on a mock world: a record with a blob restores
through `set_savestate` BEFORE any body write, the per-body / contact /
clock writes are skipped for the bodies it covers, snapshot rows are still
written on top, a record without a blob falls back to the old path, and
`set_exact_restore(false)` disables it.  SimTool compares the solver records themselves.

### End to end (headless client, `scripts/savestate_check.py`)

- Solo run with `--force-rollback every:depth` for several (every, depth)
  pairs against a control without: the journals must be bit-exact
  (`scripts/journal_trace.py` / `worst_bodies.py` worst = 0.0 on every
  body), where today the prop ball is 1.4-7.5e-02 m off per rewind.
- Four clients, lane drive, snapshots off, 0 and 150 ms: every ball's
  drift from the server (`server_client_drift.py`) at the untouched balls'
  floor, through the start pile.
- The whole matrix on x64, x86 (`build-sim-x86`) and Linux (WSL): PASS
  everywhere, and the straight-pass hashes equal across builds as before.

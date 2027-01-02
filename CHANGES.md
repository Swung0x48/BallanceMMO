# BallanceMMO for reCK2

`reck2` shares BallanceMMO's headless simulation with reCK2 and TAS Studio. We compared it with our main line, Swung0x48/BallanceMMO `x87-soft` at [`34a692125b55`](https://github.com/Swung0x48/BallanceMMO/commit/34a692125b55d2647950a0cd5fe8c6f9454a859d) on 2026-12-30. The integration needs downstream libraries. The general cleanup could go back to `x87-soft`, but we have kept it here while reCK2 is unfinished.

## Integration

| Change | Use and effect on game results |
| --- | --- |
| View update | Hosts may turn cameras, lights and score sprites after each game step, before recording the result. Pure replay and simulation default to off and share the nothing profile. Request random explicitly to preserve random draws. UpdateViewWithoutDrawing uses the public CK2 interfaces when a frame is not drawn. A presenter chooses between that call and Render. |
| Snapshot adapter | One headless table connects the host-owned service to the existing managers. Deliver the raw frame delta with the input without an additional per-frame manager callback. Input and sound retain logical state. Joint and callback records belong to physics. |
| Script adapter | The simulation target builds the adapter with `CK_ENABLE_SCRIPT_ADAPTER`, off by default. Studio also builds the shared game edits when the adapter is off. Standalone runs use CK's interpreter. With `RECK2_HOST_API_AVAILABLE`, Studio can skip unneeded graphics, sound, camera updates or random draws. Gameplay and requested outputs should stay the same. A wait retries only `Process` to avoid advancing twice. |
| Game setup | Apply player fixes and patch new explosion scripts at load time. Studio and SimTool share the legacy replay edit that bypasses Set Position in three explosion scripts. The CK2 reference keeps the redirected links in their original order for object dumps. Compiled graphs omit them. The edit can change where pieces fly compared with the original game. |
| Studio state | Save input, silent sound sources and random state for replay. Creating the default material early aligns object IDs across rendered and headless runs. Screen mode counts and x87 precision can affect IDs and pickup timing. |
| TT Simple Shadow | Script capture includes the shadow buffer so its texture, scale and floor IDs survive a restore. Other opaque buffers stay excluded. |
| TT Extra | Script capture includes the ball array in its original order so pickups can resume during flight. |
| Physics and rollback | Rollback, the plugin and SimTool share physics_RT snapshots. SimTool checks that a ball follows the same path after loading a snapshot. Public CK2 calls restore script order and values without extra writes. |
| Standalone build | The exporter pins engine sources. Studio and the standalone exporter share the session and rollback patches in `cmake/headless`. The libraries supply named surface removal and the contact comparator query. Multiplayer mode can change sleep timing and ball contact order. VxMath sorting, shared x87 settings and checked arithmetic aim to preserve the game's rounding and hull order. |
| Several worlds | Worlds can run at once, each on a thread of its own. Every physics manager has its own event log, and patching the explosion scripts keeps nothing for the process. Rooms still take turns on one thread. Drawing and sound were not made ready for this. |
| Memory of a world | physics_RT keeps what a world allocates in one region and ends the program if physics allocates without a scope. The turn of a headless engine opens that scope, and so does every bridge function that changes physics. Results are the same. |
| Handles for values | The blocks of CKBuildingBlocks read values through handles. The patch for physics in `cmake/headless` follows them in its context lines only. |
| Snapshot marks | The silent sound manager counts its changes, so a snapshot leaves it alone while no sound plays. SimTool writes the cells of data arrays through the array, as reCK2 asks, and keeps whether the array counts as sorted. Results are the same. |

## General cleanup

- Worlds taking turns on one thread share a fixed game directory but keep separate precision, movement checks and random streams. Each should play as it would alone. The earlier proposal [#13](https://github.com/Swung0x48/BallanceMMO/pull/13) needed matching library changes and closed without merging.
- Skip unchanged keys and the final redundant reset, set both Android project roots and load Windows symbols only for backtraces. These save work or fix file lookup without changing gameplay.

## Upstream changes missing here

None. This branch contains the full `x87-soft` history.

# Standalone simulation

The engine sources come from the named clones at the revisions in inputs.txt.
The CK2 pin includes the proposed child order and output write operations.
The two diffs carry BallanceMMO's session and rollback access over the current physics libraries.
Both the standalone export and Studio apply these same files. The collision surface
removal API belongs to physics_RT and the contact comparator query belongs to IVP.
They adapt the host changes from CKBuildingBlocks 9592598 and its IVP input 91aabea.
The explosion random seed belongs to the physics manager in each world.
Neither these patches nor the export changes how CK2 executes a script.

Use a new output directory for each export. Populate the host submodules and the
libraries' miniz, qhull, libx87, simde and stb submodules first.
For a disconnected Linux build with SDL 3.2.20 available locally, use

```sh
python scripts/export_headless.py --deps DEPS --out SOURCE
cmake -S SOURCE -B BUILD -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DFETCHCONTENT_SOURCE_DIR_BMMO_SDL3=SDL_PATH -DFETCHCONTENT_FULLY_DISCONNECTED=ON \
    -DBUILD_CLIENT=OFF -DBUILD_SERVER=ON -DBMMO_BUILD_SIM=ON -DBMMO_BUILD_SIM_ONLY=ON \
    -DBMMO_BUILD_PHYSICS_RT=OFF -DBMMO_PHYSICS_PORTABLE_MATH=ON \
    -DBMMO_PHYSICS_FP_STRICT=ON -DBMMO_PHYSICS_X87=SOFT -DBMMO_BUILD_ID=BUILD_ID
cmake --build BUILD --target BallanceMMOSimTool
```

To compile the optional script adapter, pass `-DCK_ENABLE_SCRIPT_ADAPTER=ON`
and supply the reCK2 host API package or its `reCK2::HostAPI` target.
Selecting a different implementation of the script classes is a separate build choice.

Studio assembles a separate player, including its random redirect and snapshot sources.
Use one recipe per output directory.

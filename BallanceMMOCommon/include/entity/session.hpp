#ifndef BALLANCEMMOSERVER_SESSION_HPP
#define BALLANCEMMOSERVER_SESSION_HPP
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

// Shared vocabulary for the collision-overhaul physics session protocol
// (docs/rooms-and-sessions-protocol.md 2.2, docs/collision-overhaul-design.md
// section 8). Kept as plain enums and POD structs so the client mod and the
// server agree on every wire value.
namespace bmmo::session {
    // The physics session protocol this build speaks.  SessionStart carries
    // the server's, SessionReady the client's, and either side ends the
    // session when they differ - old and new builds must never share a
    // session, because they would not simulate alike and nothing would say
    // why.  Bump it for any change to what the two sides compute or compare:
    //   3  the sector union (session/sector_union.hpp): every member runs
    //      every sector any member has entered, activated at the stamped tick
    //      of the Sector event the server relays, and nothing is deactivated
    //      any more, on the server either; SessionStart carries sector_lead,
    //      the lead those events are stamped with.
    //   2  sector activation as an input (the server holds the level's own
    //      checkpoint activation; a client stamps its Sector event ahead and
    //      runs the manager at that tick), the order-independent world hash,
    //      lifecycle events sent without Nagle.
    //   1  everything before 2026-10-20 (never sent; a message without the
    //      field reads as 0).
    //   5  the relayed input stream is unreliable again, with a redundancy
    //      window: session_remote_input_msg carries, per other member, the
    //      frames of the last `relay_window` ticks, the camera omitted where
    //      it did not move (session/input_relay.hpp).
    //   6  a lifecycle event is on the wire more than once: reliable, then
    //      repeated unreliably on the following ticks, the first arrival
    //      counts (session/lifecycle.hpp event_seen / event_repeats).
    //   7  the substituted frames go back to their owner: every relayed
    //      datagram carries the recipient's acked tick, held_total and
    //      epoch, and a held section naming each of its own ticks the server
    //      substituted in the last 32 and the frame applied there (late-player
    //      design 1.1); it goes to every member every tick, header-only when
    //      there is nothing else, a solo player included.
    //   8  SessionReady carries the client's capabilities (`caps`,
    //      CAP_* below), and the server may send SessionLead to a client that
    //      declared CAP_LEAD, which answers with SessionLeadAck (late-player
    //      design 2.2).
    //   9  a lifecycle event is re-stamped where the server accepts it
    //      (late-player design 3.1): SessionEvent carries origin_tick (the
    //      sender's stamp) beside tick (the tick the server applies it at,
    //      never earlier than the stamp) and state bits (EVENT_STATE_*); it
    //      is relayed to every member, the owner included, and every
    //      receiver keys, orders and guards a player's events on the origin.
    //  10  a resync anchors at base-1 (resync design 2.3, step A3):
    //      SessionAssign carries flags (ASSIGN_FLAG_STATE_FOLLOWS, on the
    //      reliable copy and every unreliable repeat), and the resynced member
    //      alone gets SessionResyncState - the server's state at the end of
    //      tick base-1: the rows, the sector union, the portable script
    //      record, every ball's navigation and the server's IVP savestate -
    //      instead of a full snapshot broadcast to every member; a member
    //      declares it can (SessionReady caps CAP_RESYNC_STATE).
    //  11  the trafo as a lockstep input (docs/trafo-replication-design.md,
    //      step T2): SessionEvent type Trafo (ball_type = the piece type,
    //      flags TRAFO_*, position = the explosion's referential), accepted
    //      through the server's per-(player, type) ledger and relayed to
    //      every member; SessionStart carries world_options (the sector
    //      placement design's u32 after `protocol`; bit WORLD_TRAFO_INPUTS);
    //      SessionReady caps CAP_TRAFO_INPUTS; SessionResyncState carries the
    //      trafo ledger; the portable script record carries the trafo sets'
    //      scripts (version 2) when the world option is on.
    //  12  the sector placement on the wire (docs/sector-placement-design.md
    //      5, step S5): world_options bit WORLD_PLACEMENT_CLONES (a world
    //      with it gives every PH row its own object); SessionReady carries
    //      the client's placement signature (`anchor_placement`, after
    //      `caps`) and CAP_PLACEMENT, and the server compares the signature
    //      of every member that declares the cap with its own world's -
    //      late joiners included - and refuses a member without the cap in
    //      a session with the bit.
    //  13  the server's wait in the relay header (late-player design 2.5,
    //      step R12, the user's decision of 2026-10-27): every
    //      session_remote_input_msg ends its header with wait u8, the
    //      recipient's wait at the server (session/lateness.hpp
    //      server_wait_meter), which a session-core client adds to its
    //      rollback reach's margin of 8.
    //  14  the airship zone (step BALA, the user's airship rule of
    //      2026-10-28): every world runs the zone's pair rule and freezes a
    //      ghost in it (physics_state.hpp airship_zone_set), and a member
    //      whose own ball is in the zone sends SessionGhostPose, which the
    //      server relays to the others for display (message/
    //      session_ghost_pose_msg.hpp; both retired at 17).
    //  15  the spawn ghost (steps SPGH, SPGH2, the user's spawn rule of
    //      2026-10-28): every world runs the spawn area's pair rule
    //      (physics_state.hpp spawn_ghost_set), a Physicalize flagged
    //      PHYSICALIZE_FLAG_SPAWN begins a ball's ghost life in every world,
    //      and the IVP savestate a SessionResyncState carries is format 3 -
    //      it holds the rule's per-group state, so a late joiner and a
    //      resynced member take the server's.  No message layout changed.
    //  16  the proximity union on the clients and BodyRevived retired
    //      (docs/world-agreement-gaps-design.md 2.3-2.6, 5; steps G3 and G5,
    //      one release): under WORLD_PROXIMITY_UNION every world - the
    //      server and each client - rewires the mechanism proximity blocks
    //      and identity reads and places them before the leavers and the
    //      events (a client: before its tick's held body changes, live and
    //      in every replayed tick) by the block's metric with a hold; no
    //      client sends BodyRevived and the server drops any it receives;
    //      SessionReady carries the client's mechanism-class probe signature
    //      (`anchor_probes`, after `anchor_placement`), which the server
    //      compares with its world's, late joiners included.
    //  17  SessionGhostPose retired (step BALL, the user's decision of
    //      2026-10-28 "switch to the old path"): a ghost in the airship zone is shown at
    //      its owner's legacy ball stream (OwnedCompressedBallState, which
    //      the server relays inside a physics room as outside one) - the
    //      retail host hands the spirit ball back to the legacy update while
    //      the zone keeps its body frozen in every world.  No client sends
    //      the pose and the opcode is gone (it was the last one: no other
    //      opcode moved).
    //  18  member lives (docs/world-agreement-gaps-design.md 2.7, 2.8, 5;
    //      step M1): SessionMember (server -> client: a life of a member
    //      added at J or removed at R, with its player_entry); player_entry
    //      carries the life (`life`, u16, from 1; the n-th add of an id in
    //      the session), so SessionStart lists each member's current life;
    //      session_event_msg ends with `life` (the server fills it on relay,
    //      a client sends 0); a leave with a ball always goes through the
    //      runner's queue (its Unphysicalize at `next`, the PLAYER(-) at
    //      `next + 1`); a join order is free again only after its life was
    //      removed from the server's world (J2); a late joiner's base is at
    //      or after every leaving life's removal.
    //  19  per-player mechanism units (docs/world-agreement-gaps-design.md
    //      2.10, 5; step Q7): under WORLD_PLAYER_MECHANISMS every world
    //      copies, once per mechanism slot, the sub-graph of a mechanism
    //      script that acts on the ball whose identity it reads (the fan's
    //      force, the rope bridge's stone test); slot k serves the ball of
    //      the life holding join order k.  SessionStart carries the slot
    //      count K (`mechanism_slots`, u8 after `world_options`); the server
    //      hands out join orders below K only (a joiner waits for a
    //      retiring order, or is refused the physics session when every
    //      order below K is held); SessionReady's anchor_probes covers the
    //      units, K and every copy's structure.
    //  20  the Level 1 tutorial switched off (docs/record-format-gaps-
    //      design.md 8 row K3 = C4, option (c) of 11 Q1; step RK3): under
    //      WORLD_SESSION_CLOCK every world of a Level 1 session activates
    //      the tutorial's exit (game/tutorial_exit.hpp) before its frame
    //      kTutorialExitFrame (10) after its own anchor.  The exit does not
    //      take before frame 16: every world is still frozen in its frames
    //      9..15 (the tutorial's first 0), at the same session ticks for the
    //      founders, at its own for a late joiner (record-format-gaps-
    //      design.md, As built (step RK3); a decision with the user, closed
    //      by protocol 22).  No message layout changed; the journal header's
    //      world_options carries the bit (no journal version of its own).
    //  21  trafo piece sets keyed by (player, life) (step TRL; the user,
    //      2026-10-29: 'Key by life, no resume'): every world builds a set
    //      per life of a member (a rejoin's new life never inherits its old
    //      life's set; the old one fades and retires beside it), named by
    //      session/trafo_input.hpp trafo_life_label ("<p>" for life 1 - the
    //      names before - "<p>L<n>" for a later life); a Trafo event acts on
    //      the set of the life it carries (session_event_msg `life`); the
    //      SessionResyncState trafo ledger gives each entry its life (a
    //      trailing u16 per entry after the ledger: a state without it reads
    //      as life 1); the server's trafo acceptance is per (player, life,
    //      type).  Journal v9.
    //  22  the Level 1 tutorial's frame-9 freeze held (step RK3H; the user,
    //      2026-10-29: 'Hold frame-9 write'): under WORLD_SESSION_CLOCK on
    //      Level 1 every world also holds the tutorial's first time-factor
    //      write (Gameplay_Tutorial / Init's Set Physics Globals, 0 in frame
    //      9) at the in-play 2.0 from its anchor on
    //      (game/tutorial_exit.hpp tutorial_factor_hold), so no world
    //      freezes in its frames 9..15 any more; a world without the hold
    //      would, hence the number.  No message layout changed; no journal
    //      version (the header's world_options carries the bit; a journal
    //      of protocol 20/21 under the bit replays with the hold and
    //      diverges at its frame 9 by construction).  Step DX2 (FULL
    //      close-out, D5 / RK3F, 'D5: a') holds Gameplay_Refresh's
    //      'Tutorial freeze/unfreeze' factor write onto the same constant
    //      (a Refresh in frames 9..15 wrote 0 in its world alone); no number
    //      taken (the step names none; server and clients are rebuilt
    //      together).
    //  23  every force block outside the units and the trafo sets named in
    //      the savestate by its world-independent alias (FULL step WFA;
    //      world-agreement-gaps-design.md §4.3, "As built (step WFA)";
    //      physics/force_alias_table.hpp): a controller the blob carried as
    //      "rt:force/<block id>" (this world's CK_ID) is "force:<owner>/<n>"
    //      in every world, so the server's resync and join blobs name
    //      controllers a client of another number would not match.  No
    //      message layout changed; no journal version.
    //  24  the session start as a handshake (FULL step SAXH, Q-SAX; the
    //      user, 2026-10-31): SessionAssign carries its copy's server
    //      instant and the member's start instant (two trailing i64s), the
    //      members present at the start get ASSIGN_FLAG_SCHEDULED and hold
    //      until a SessionStartAt names their start instant, every
    //      assignment / start copy is answered by a SessionClockAck (the
    //      clock samples), SessionStartStatus says why the start waits
    //      (session/start_handshake.hpp; lockstep-without-snapshots.md
    //      "As built (FULL step SAXH)"); a member that already started on a
    //      superseded start answers CLOCK_ACK_STARTED and the server commits
    //      that start (START_AT_FLAG_COMMIT).  No journal version: nothing the
    //      journal records changed.
    //  25  lifecycle events on the input datagram (FULL step EVI, plan step
    //      21's protocol work; late-player-design.md §3.4 option (b), "As
    //      built (step EVI)"): session_input_msg ends with nevents u8 and
    //      each piggybacked event's whole serialized session_event_msg (u16
    //      length + bytes); the client core carries its own Physicalize,
    //      Unphysicalize, Sector and Trafo events in every input datagram
    //      from the send until stamp + 7 (every datagram that carries the
    //      stamp's frame) instead of DX8's separate unreliable copies, and the
    //      server takes them through the event intake before the frames.  A
    //      protocol-24 input datagram (no nevents) is refused.  No journal
    //      version: nothing the journal records changed.
    //  26  SessionStartStatus carries the start it describes (FULL step
    //      SAXR, the user's decision 64): a trailing u32 `seq` (0 for the
    //      assignment phase, the current start for a wait, the start a
    //      postponement or a refusal moved away from, the committed start for
    //      a commit); the client core drops a status of an older start than
    //      the one it follows (client_core.cpp on_session_start_status).  No
    //      journal version: the journal records no status.
    //  27  SessionClockAck's CLOCK_ACK_START_TOO_LATE is a reliable start
    //      lateness report, not a clock sample. The member is refused alone.
    //      No journal version: nothing the journal records changed.
    //  28  The airship zone is reversible (step AZX, the user's decision 79):
    //      event_type::AirshipRelease carries the owner's ball state at the
    //      release tick R it proposed on leaving the zone (no y faces any
    //      more); accepted only while R is not simulated, refused to the
    //      owner alone otherwise. The journal's event record appends the
    //      release state for that type.
    //  29  The relay is acknowledged (docs/relay-protocol-design.md, the
    //      user's decisions of 2026-11-03): session_input_msg carries
    //      relay_ack, the newest tick the client holds every member's relayed
    //      frame for, and its frames omit a camera equal to the frame
    //      before's; session_remote_input_msg carries every other member's
    //      frames for every tick after the recipient's acknowledgement
    //      (from, part, parts), as runs, each camera a one-byte id of the
    //      session's dictionary with the definitions the recipient may lack.
    //      A recipient whose acknowledgement is older than the server's
    //      history (kRelayHistory, 128 ticks) resyncs.  No journal version:
    //      nothing the journal records changed.
    //  30  Camera headings (docs/relay-protocol-design.md 4.7, the user's
    //      decision of 2026-11-04): the owner snaps its camera to the quarter
    //      turns of its first one (session/camera_heading.hpp), and both
    //      input messages carry a frame's camera as a 3-bit code in the top
    //      bits of ball_type - a quarter turn of the stream's base, the zero
    //      rows, or inline (the rows, the base from that tick on) - with the
    //      base attached while the receiver may lack it.  The relay's camera
    //      dictionary is gone.  No journal version: the journal records rows.
    //  31  A relay entry may end before the datagram's tick (an extension:
    //      nruns 0, then flags, nruns, back) - a leaver's last frames keep
    //      coming until each recipient acknowledges them, and every run of
    //      consecutive ticks after the acknowledgement is relayed, not only
    //      the one reaching the newest tick; the base flag moved into the
    //      extension (an entry of 128 runs no longer reads as base-flagged).
    //      No journal version.
    //  32  The session start shows every wait (step SPL, the user's decisions
    //      of 2026-11-04): SessionBootStatus (a new opcode after
    //      LoginAcceptedV4) tells the room's members which phase of the
    //      server's world boot runs (boot_phase), from the room's start to
    //      the SessionStart; the client restarts its level at the
    //      SessionStart and counts down 3-2-1 after its own placement, before
    //      its SessionReady, so the start barrier (kStartBarrierTimeout) is
    //      20 s instead of 8.  No journal version: the journal records no
    //      boot status.
    //  33  Lifecycle messages ride the acknowledged relay (docs/relay-
    //      protocol-design.md 4.9, the user's decisions of 2026-11-04): a
    //      SessionEvent or SessionMember goes reliably and then in every relay
    //      datagram to its member from the first that carries it until the
    //      member's acknowledgement reaches that datagram's tick - the events
    //      section after the held one, compact (a session-wide recipe
    //      dictionary, a pose table per datagram) - instead of six unreliable
    //      copies over twelve ticks; a client's own piggybacked events ride
    //      until the server's header acknowledges them, not only to stamp + 7.
    //      No journal version.
    //  34  BallStateMute: a session member names the players whose legacy
    //      ball stream it does not need (its live mirrors) and the server
    //      leaves them out of its OwnedCompressedBallState; and the resync /
    //      late-join state travels as one zstd frame, against a reference
    //      both sides hold when there is one (docs: the 2026-11-08 public
    //      test's bandwidth notes).  No journal version.
    //  35  The portable script record's copies of unbound mechanism slots
    //      (R1, game/script_replay.hpp portable section bit 3): a resync /
    //      late-join state carries every slot's unit copies, the unbound
    //      ones included, and the client writes the server's images of the
    //      copies its record leaves out instead of its copy-step bases; a
    //      record without the bit is refused.  No journal version (a client
    //      journal's resync record holds the portable record as received).
    //  36  World rules: the airship zone's column gets y faces, 32.5 m below
    //      and 1024 m above the airship's start (its PH row; Level 13's end
    //      spiral crossed the unbounded column once a lap), and the airship
    //      release wakes the remade ball before writing its velocity
    //      (wake_mode::wake_moving: the release used to leave it at ~18% of
    //      its speed).  No wire change, no journal version: worlds of 35 and
    //      36 step differently, which the build id refuses anyway.
    //  37  The relay's hints (session/input_relay.hpp, relay-protocol design
    //      4.10; the server's physics.input_hints): a SessionRemoteInput may
    //      end with what the other members' frames queued at the server hold
    //      for the ticks after its newest one, and a client predicts those
    //      mirrors with them instead of hold-last.  With the option off the
    //      datagrams are byte for byte 36's.  No journal version (a hint is
    //      a prediction: no world's inputs change).
    //  38  SessionTelemetry (session_telemetry_msg.hpp, step A6): a member
    //      reports its frame times, rewinds and resyncs to the server every
    //      kTelemetryTicks; the server logs it, nothing else reads it.  A 37
    //      server would log every one as an invalid opcode.
    //  39  Explosions seeded by join order (WORLD_TRAFO_SEED_JOIN_ORDER,
    //      trafo-replication design 2.6): a relayed Trafo event carries its
    //      life's join order (session_event_msg::join_order), and the
    //      resync ledger each entry's.  A 38 peer seeds by player id.
    //  40  A SessionResyncState's (and a join's) blob is savestate format 4
    //      (step F3X: every controller's owner, so a restore puts two balls'
    //      same-named navigation controllers back in their places).  No
    //      message layout changed; a 39 peer would refuse the blob at its
    //      first resync, so it is refused at the handshake instead.  The
    //      journal format is unchanged (the RESYNC blob is opaque; the reader
    //      takes formats 2 to 4).
    //  41  SessionIntent (session_intent_msg.hpp, step INT): a member sends
    //      each player intent it journals (a level reset with its source,
    //      the level left, the pause menu opened and closed, the last life
    //      lost) with the session tick it applies at; the server journals it
    //      (member_intent) and no world reads it.  A 40 server would log each
    //      as an invalid opcode, so the handshake refuses it.
    //  42  Fork detection, step FD1 (session/world_check.hpp): a member
    //      declaring CAP_WORLD_CHECK sends a SessionWorldReport of its
    //      retired rows at every sample tick, the server compares it with
    //      its own rows and sends SessionWorldFork notices of an episode
    //      that differs.  Report only: no world changes.  A 41 peer would
    //      log each as an invalid opcode, so the handshake refuses it.
    //  43  Fork heal, step FD3b (the fork detection design 15.4): the
    //      server heals a member whose world differs with its state of one
    //      tick X applied in place (SessionResyncState flags IN_PLACE and
    //      the episode), verifies it from the next reports (schema 2: the
    //      heal's X, the held reference, k, HEAL_MISSED), retries in place
    //      every 10 s and takes a member whose heals do not hold out of the
    //      physics session (SessionWorldFork healing / kick); SessionResync
    //      carries a reason byte.  A 42 peer reads neither, so the handshake
    //      refuses it.
    //  44  The own path, step GAP: SessionResyncState's body ends with the
    //      receiving member's own ball over the ticks before S the server
    //      stepped with a substitute for its input (a first tick, a count,
    //      three floats a tick), for the level's own-ball polls those ticks
    //      never had in that member's game (game/trafo_catchup.hpp).  A 43
    //      peer's body reader stops before it, so the handshake refuses it.
    constexpr uint32_t PHYSICS_PROTOCOL_VERSION = 44;
    // The protocol whose SessionStart entries carry `life` (step M1).
    constexpr uint32_t PHYSICS_PROTOCOL_MEMBER_LIVES = 18;
    // The protocol whose SessionStart carries `mechanism_slots` (step Q7).
    constexpr uint32_t PHYSICS_PROTOCOL_PLAYER_MECHANISMS = 19;

    // session_ready_msg::caps bits: what the client can do beyond the
    // protocol's baseline.  CAP_LEAD: it applies a SessionLead (slews its
    // clock, amends and forces the held range) and acknowledges it; the
    // server sends SessionLead to nobody else (late-player design 2.2).
    constexpr uint32_t CAP_LEAD = 1u << 0;
    // Protocol 10 (resync design 2.3, step A3): the client applies a
    // SessionResyncState (the session core).  A resync of a member without it
    // (the legacy retail path) is answered as before protocol 10: an
    // assignment without flags and a full snapshot broadcast to every member.
    constexpr uint32_t CAP_RESYNC_STATE = 1u << 1;
    // Protocol 11 (trafo-replication design 2.14, step T2): the client runs
    // the trafo as an input - its own trafo scripts held and sent as Trafo
    // events, every member's piece set built and driven by the relayed ones
    // (the session core).  The design named bit 1, which CAP_RESYNC_STATE
    // took at protocol 10.  A member that does not declare it is refused by
    // a session whose world_options has WORLD_TRAFO_INPUTS.
    constexpr uint32_t CAP_TRAFO_INPUTS = 1u << 2;
    // Protocol 12 (sector placement design 2.4, 5; step S5): the client's
    // host computes the placement signature of its world at every anchor
    // (session_capabilities::placement) and builds the copies when the
    // session's world_options has WORLD_PLACEMENT_CLONES.  SessionReady's
    // anchor_placement is then the host's signature and the server ends the
    // session when it differs from its own world's (late joiners too: the
    // signature does not depend on time).  A member without it (the legacy
    // retail path; the headless host before step S6, the retail core host
    // before S10) sends 0, which is not compared; it was refused by a
    // session with WORLD_PLACEMENT_CLONES, and since step B9DX by every
    // session (session_ready_refusal below: the bit marks the session core).
    constexpr uint32_t CAP_PLACEMENT = 1u << 3;
    // Protocol 42 (fork detection step FD1): the client sends a
    // SessionWorldReport at every sample tick and answers SessionWorldFork;
    // declared only with CAP_RESYNC_STATE (the session core with rollback
    // on).  A member without it is never compared.
    constexpr uint32_t CAP_WORLD_CHECK = 1u << 4;

    // session_start_msg::world_options bits (protocol 11): what every world
    // of the session runs, fixed by the server for the session's life (never
    // a per-client choice).  Bit 3 is WORLD_SESSION_CLOCK (step RK3); bit 4
    // is WORLD_PLAYER_MECHANISMS (step Q7).
    // WORLD_PLACEMENT_CLONES (protocol 12, sector placement design 2.4, step
    // S5): every PH row whose object another row already places at another
    // matrix gets its own copy at the anchor (game/sector_placement.hpp), so
    // a player entering the next sector changes nothing in the previous one;
    // the server's config physics.placement_clones (default on since the
    // retail core host builds the copies, step S10).  WORLD_TRAFO_INPUTS
    // (trafo-replication design 2.14): every member has its own trafo piece
    // set in every world, the trafo's explosion and reset are Trafo events,
    // a piece never collides with a local body (PE_Balloon*).
    constexpr uint32_t WORLD_PLACEMENT_CLONES = 1u << 0;
    constexpr uint32_t WORLD_TRAFO_INPUTS = 1u << 1;
    // WORLD_PROXIMITY_UNION (docs/world-agreement-gaps-design.md 2.2-2.4,
    // 5): every world puts its mechanism proximity frames, identity cells
    // and latches by one rule (session/proximity_rules.hpp,
    // game/proximity_union.hpp) from the balls with a body at the end of the
    // previous tick, before that tick's lifecycle changes.  Step G2 built the
    // server's world under it (physics.proximity_union, default off; the
    // journal header's world_options carries it, SimTool's --replay-session
    // honours it); the clients run it from step G3 (protocol 16:
    // SessionReady's anchor_probes), and the server's default turned on with
    // it; under the bit BodyRevived is retired (step G5).  Step UOFF (the
    // user, 2026-10-31): the bit-clear path is gone - the server sets the bit
    // in every session (physics.proximity_union is ignored), a client core
    // refuses a SessionStart without it, and every world (SimTool's
    // included) runs the union whatever a journal header says.  The bit
    // stays on the wire, always set (no protocol change for it).
    constexpr uint32_t WORLD_PROXIMITY_UNION = 1u << 2;
    // WORLD_PLAYER_MECHANISMS (docs/world-agreement-gaps-design.md 2.10, 5;
    // step Q7, protocol 19): one mechanism responds to every player - every
    // world copies the per-player units (session/mechanism_units.hpp) K
    // times at its anchor (game/proximity_union.hpp) and binds slot k to the
    // ball of the life holding join order k (the units are placed by the
    // union's place; WORLD_PROXIMITY_UNION is always set since step UOFF).
    // Bit 4: bit 3 is reserved by the record-format design's
    // WORLD_SESSION_CLOCK (docs/record-format-gaps-design.md).  The server's
    // config physics.player_mechanisms (default on).
    constexpr uint32_t WORLD_PLAYER_MECHANISMS = 1u << 4;
    // WORLD_SESSION_CLOCK (docs/record-format-gaps-design.md 2.4, 5, 8 row
    // K3 = C4; step RK3, protocol 20; step RK3H, protocol 22): the Level 1
    // tutorial switched off in every world, and the time factor of every
    // world a function of the session's inputs alone.  Built as option (c)
    // of the design's 11 Q1 (the user's decision of 2026-10-24), not 2.4's
    // hold: on Level 1 every world - the server's, the headless client's,
    // the retail core host's - activates the tutorial's exit event right
    // before frame 10 after its own anchor, counted in world steps
    // (game/tutorial_exit.hpp: the main branch's edit_Gameplay_Tutorial), so
    // the tutorial is off in sessions.  The exit takes only in frame 16, and
    // the tutorial's own first write (0, frame 9) froze every world in its
    // frames 9..15 (RK3's gate); since step RK3H (the user, 2026-10-29:
    // 'Hold frame-9 write') that one write is held at the in-play 2.0 from
    // each world's anchor on (tutorial_factor_hold), so no world freezes;
    // since step DX2 Gameplay_Refresh's tutorial freeze write is held with it.
    // Other levels: no effect.  The server's config physics.session_clock
    // (default on).
    constexpr uint32_t WORLD_SESSION_CLOCK = 1u << 3;
    // WORLD_TRAFO_SEED_JOIN_ORDER (trafo-replication design 2.6; protocol
    // 39): an explosion's seed mixes the life's join order where it mixed
    // the player id, so the same recipe explodes the same pieces in every
    // session (an id is a random connection handle).  The server sets it in
    // every session; a journal without it (an older session) replays with
    // the id.
    constexpr uint32_t WORLD_TRAFO_SEED_JOIN_ORDER = 1u << 5;
    // The level the tutorial runs on, and the frame (1-based: world steps
    // since the anchor, the first step after it is frame 1) right before
    // which every world activates its exit under WORLD_SESSION_CLOCK - the
    // main branch's 10-frame delay, which the user says is necessary (the
    // tutorial writes its first 0 in frame 9).  game/tutorial_exit.hpp
    // finds and activates it; the core (client worlds) and physics_world
    // (the server's) decide when, from these.
    constexpr int SESSION_CLOCK_TUTORIAL_LEVEL = 1;
    constexpr int SESSION_CLOCK_TUTORIAL_EXIT_FRAME = 10;
    // Step RK3H: the frame whose behaviour pass runs the tutorial's first
    // time-factor write (Gameplay_Tutorial / Init, 0; K0's --globals-trace,
    // tick 8) - the write every world holds at the in-play factor from its
    // anchor on (game/tutorial_exit.hpp tutorial_factor_hold), before the
    // exit, which takes in frame 16.  (Step DX2: the same hold also covers
    // Gameplay_Refresh's tutorial freeze write, whatever frame it runs in.)
    constexpr int SESSION_CLOCK_TUTORIAL_FREEZE_FRAME = 9;
    static_assert(SESSION_CLOCK_TUTORIAL_FREEZE_FRAME >= 1
                  && SESSION_CLOCK_TUTORIAL_FREEZE_FRAME < SESSION_CLOCK_TUTORIAL_EXIT_FRAME,
                  "the hold is made at the anchor, before frame 1, and covers the write the exit cannot pre-empt");
    // The one statement of the decision, for every world (the client core's
    // tutorial_off() and the server's physics_world): a world switches the
    // Level 1 tutorial off - its exit before frame 10, its frame-9 write
    // held from the anchor - when the session carries WORLD_SESSION_CLOCK
    // and plays Level 1.
    constexpr bool session_clock_tutorial_off(bool session_clock, int level) {
        return session_clock && level == SESSION_CLOCK_TUTORIAL_LEVEL;
    }
    // The one statement of the timing rule, for every world (the client
    // core's pre_step and the server's physics_world::tick): the exit is due
    // in the frame whose world has stepped `frames_stepped` times since its
    // anchor (0 in the first frame after it) when the next step is frame
    // `exit_frame`.  Each host counts its own steps from its anchor, never
    // from a session tick (the server's tick_ starts at the start base).
    constexpr bool tutorial_exit_due(int64_t frames_stepped,
                                     int exit_frame = SESSION_CLOCK_TUTORIAL_EXIT_FRAME) {
        return frames_stepped >= 0 && frames_stepped + 1 == exit_frame;
    }

    // Who a session admits (the server's SessionReady handling; step B9DX,
    // the user's answer 7 of 2026-10-28, quoted in docs/roadmap.md 2: refuse
    // it outright, stop keeping clients without the session core
    // compatible).  The server serves a physics session only to a member
    // that runs the session core, whatever the session's world_options.  No
    // new bit and no protocol change: since steps S6 / S10 both session-core
    // hosts declare CAP_PLACEMENT in every SessionReady (the host capability
    // session_capabilities::placement, set unconditionally by the headless
    // host and the retail core host, with or without
    // WORLD_PLACEMENT_CLONES), and a client without the session core (the
    // legacy retail path, deleted at R7, FULL step LGD) declares no
    // capability at all (caps 0).  A session with
    // WORLD_TRAFO_INPUTS still refuses a core member that does not run the
    // trafo inputs (the headless --no-trafo-cap / --no-script-replay arms).
    // A refused member leaves the session, not the room.
    enum class ready_refusal : uint8_t {
        none = 0,
        no_session_core,   // no CAP_PLACEMENT: a client without the session core
        no_trafo_inputs,   // WORLD_TRAFO_INPUTS without CAP_TRAFO_INPUTS
    };
    inline ready_refusal session_ready_refusal(uint32_t caps, uint32_t world_options) {
        if (!(caps & CAP_PLACEMENT)) return ready_refusal::no_session_core;
        if ((world_options & WORLD_TRAFO_INPUTS) && !(caps & CAP_TRAFO_INPUTS)) return ready_refusal::no_trafo_inputs;
        return ready_refusal::none;
    }
    // The SessionEnd reason the refused member is sent (the retail mod shows
    // it in the chat: "Physics session N over (ended by the server: ...)").
    inline const char* ready_refusal_reason(ready_refusal refusal) {
        switch (refusal) {
        case ready_refusal::no_session_core:
            return "this server runs physics sessions only for clients with the session core, and this client runs "
                   "the legacy session path (turn it on: session core on)";
        case ready_refusal::no_trafo_inputs:
            return "this session runs the trafo as an input (world option trafo inputs) and "
                   "this client cannot (it needs the session core: session core on)";
        case ready_refusal::none: break;
        }
        return "";
    }
    // Step DX7 (the user's answer 8 of 2026-10-29: a placement mismatch
    // refuses that member alone, with a reason echoed to it): the SessionEnd
    // reason a member whose anchor placement signature differs from the
    // server's is sent, at the start or as a late joiner (sector placement
    // design 5, 12.8).  Both signatures as 16 hex digits; at most MAX_REASON.
    // The retail mod has no placement switch (its sector placement is on
    // with the session core), so the text names the build and the map.
    inline std::string placement_mismatch_reason(uint64_t client, uint64_t server) {
        static const char digits[] = "0123456789abcdef";
        const auto hex = [](uint64_t v) {
            std::string out(16, '0');
            for (int k = 15; k >= 0; --k, v >>= 4) out[static_cast<size_t>(k)] = digits[v & 0xfu];
            return out;
        };
        return "placement signature mismatch: yours " + hex(client) + ", the server's " + hex(server)
            + " - this client's level holds other sector placement copies than the session's; "
              "use the server's BallanceMMO build and the same map";
    }

    // session_assign_msg::flags (protocol 10).  STATE_FOLLOWS: a
    // SessionResyncState of tick first_tick - 1 follows on the reliable
    // channel, to this member only; the client anchors its history there
    // and applies it as that tick (resync design 2.6).
    constexpr uint8_t ASSIGN_FLAG_STATE_FOLLOWS = 1u << 0;
    // Protocol 24 (FULL step SAXH): the assignment of a member present at
    // the start.  The client renumbers onto the base but keeps holding its
    // anchor: its first frame waits for the instant a SessionStartAt names
    // (session/start_handshake.hpp), which every member of the start shares.
    constexpr uint8_t ASSIGN_FLAG_SCHEDULED = 1u << 1;
    // session_start_at_msg::flags (protocol 24).  CORRECTION: the instant
    // the frame `first_tick` of a member that already started (a late
    // joiner, which starts on its assignment's arrival) was due; the client
    // catches up the whole ticks it started late.  Without it: the shared
    // start instant of a scheduled start.
    constexpr uint8_t START_AT_FLAG_CORRECTION = 1u << 0;
    // COMMIT: a member already started on start `seq` (its postponement
    // reached it after that start's instant), so that start is the
    // session's: a member still holding starts at once and catches up the
    // whole ticks since its instant `start_us`; one that started on a later
    // start catches up the difference.
    constexpr uint8_t START_AT_FLAG_COMMIT = 1u << 1;
    // session_clock_ack_msg::kind (protocol 24): what the acknowledged copy was.
    constexpr uint8_t CLOCK_ACK_ASSIGN = 0;
    constexpr uint8_t CLOCK_ACK_START = 1;
    // The answer of a member that already STARTED to a start message it got
    // too late: `seq` is the start it started on (the server commits it).
    constexpr uint8_t CLOCK_ACK_STARTED = 2;
    constexpr uint8_t CLOCK_ACK_START_TOO_LATE = 3;
    // session_start_status_msg::phase (protocol 24).
    enum class start_status_phase : uint8_t {
        waiting_assign = 0,   // waiting for members to confirm their assignment
        waiting_start = 1,    // waiting for members to confirm the start instant
        postponed = 2,        // the start instant moved (a member had not confirmed)
        refused = 3,          // a member was refused (it never confirmed)
    };
    // session_boot_status_msg::phase (protocol 32): the phase of the server's
    // world boot that has just begun.
    enum class boot_phase : uint8_t {
        booting_game = 0,     // the engine and the game's composition, up to the main menu
        entering_level = 1,   // the level requested through the menus, loaded, its counters recorded
        preparing_world = 2,  // the anchor: the counters restored, the mechanisms placed, the players added
    };

    // Wire limits, mirroring entity/room.hpp's approach: hard caps so a
    // forged count can never make a reader allocate unbounded memory.
    constexpr size_t MAX_PLAYERS_PER_SESSION = 64;
    constexpr size_t MAX_INPUT_FRAMES = 8;
    // Lifecycle events one input datagram may carry (protocol 25, step EVI);
    // the sender's byte budget (session/event_piggyback.hpp kInputDatagramBudget) binds
    // long before this cap does.
    constexpr size_t MAX_INPUT_EVENTS = 16;
    constexpr size_t MAX_RELAY_FRAMES = 128;    // frames per member in one relayed datagram: the server's history (input_relay.hpp kRelayHistory)
    constexpr size_t MAX_BODIES_PER_SNAPSHOT = 1024;
    constexpr size_t MAX_NAME = 64;
    constexpr size_t MAX_REASON = 256;
    // Shared cap for every per-recipe sub-list in a Physicalize event
    // (convex meshes, spheres, concave meshes); each list's own wire count is
    // a u8, so this only needs to keep a forged count from looking plausible,
    // not to prevent integer overflow.
    constexpr size_t MAX_CONVEX = 8;

    // session_event_msg payload discriminator.
    enum class event_type : uint8_t {
        Physicalize = 0,
        Unphysicalize = 1,
        Sector = 2,
        Finish = 3,
        BodyRevived = 4,
        // Protocol 11 (trafo-replication design 2.2): a trafo's explosion or
        // reset of one piece type (ball_type) of the player's own set;
        // flags session/trafo_input.hpp TRAFO_*; position the explosion's
        // referential (zeros for a reset).
        Trafo = 5,
        // Protocol 28 (step AZX): the owner's ball leaves the airship zone's
        // ghost span at `tick` in the state `release` - every side remakes
        // the body there and applies that state.
        AirshipRelease = 6,
    };

    struct airship_release_state {
        double position[3] = {};
        double rotation[4] = {};
        float linear[3] = {};
        float angular[3] = {};
    };

    // One type set of the trafo ledger a resync or join state carries
    // (trafo-replication design 4.7; protocol 11): the three type sets of
    // EVERY set the server's world holds at the state's tick S - a member's
    // set that never exploded and a leaver's set between its final resets
    // and its retirement included (step T2's review: the portable record
    // lists every selected set's scripts, and a client must hold exactly
    // those sets to take it).  The explosion's seed follows from (session
    // seed, player, explode_applied, type).
    struct trafo_ledger_entry {
        uint32_t player = 0;
        uint16_t life = 1;            // protocol 21 (step TRL): the life whose set this is
        uint8_t type = 0;             // 0 wood, 1 stone, 2 paper
        bool has_explosion = false;   // an explosion applied at or before S (explode_applied, position valid)
        uint32_t explode_applied = 0;
        float position[3] = {};
        bool has_bodies = false;      // its pieces have bodies at the end of S
        bool has_reset = false;       // a reset applied after that explosion, at or before S
        uint32_t reset_applied = 0;
        bool final = false;           // the type set's TRAFO_FINAL reset was applied at or before S
        uint32_t final_applied = 0;   // the set's newest TRAFO_FINAL reset (retirement: + history_ticks)
        // Protocol 39: the life's join order, the seed's member term under
        // WORLD_TRAFO_SEED_JOIN_ORDER (a leaver's life a late joiner was
        // never told of); 255 = unknown (not used).
        uint8_t join_order = 255;
    };

    // session_snapshot_msg body kind.
    enum class body_kind : uint8_t {
        Ball = 0,
        Mechanism = 1,
    };

    // session_input_msg::input_frame::keys bits. The four leaves are the
    // SetPhysicsForce blocks in Ball Navigation (design doc 8.1).  KEY_SHIFT /
    // KEY_SPACE: the camera's turn key (Shift by default: Shift + Left/Right
    // turns the camera) and raise key (Space), as the game's "Keyboard" array sets
    // them - recorded (since 2026-11-05, game::navigation_graph::
    // camera_bits_from_state; never before), consumed by no world.
    constexpr uint8_t KEY_LEAF_0 = 1u << 0;
    constexpr uint8_t KEY_LEAF_1 = 1u << 1;
    constexpr uint8_t KEY_LEAF_2 = 1u << 2;
    constexpr uint8_t KEY_LEAF_3 = 1u << 3;
    constexpr uint8_t KEY_SHIFT  = 1u << 4;
    constexpr uint8_t KEY_SPACE  = 1u << 5;

    // session_input_msg::input_frame::flags bits. nav_active mirrors the
    // client's current BallNav activate/deactivate state so the server can
    // reproduce the Key Event On/Off transitions (design doc 8.1).
    constexpr uint8_t INPUT_FLAG_PHYSICALIZED = 1u << 0;
    constexpr uint8_t INPUT_FLAG_PAUSED       = 1u << 1;
    constexpr uint8_t INPUT_FLAG_NAV_ACTIVE   = 1u << 2;

    // The tick a substituted input came from when it is the default frame:
    // nothing of the player had arrived yet (session/timeline.hpp
    // input_buffer::take, the held records of session_remote_input_msg).
    constexpr uint32_t INPUT_SOURCE_DEFAULT = 0xFFFFFFFFu;

    // The session's fixed tick rate: every host steps this many ticks a
    // second.  The one definition: a tick's length below and every duration
    // counted in ticks derive from it - a duration is written as
    // seconds * TICK_RATE, never as a tick count.  `int`, the type of the
    // literal 66 it replaced, so every expression keeps its type.
    constexpr int TICK_RATE = 66;
    // One tick: in seconds, in milliseconds, in microseconds, as the
    // engines' fixed step delta (CKTimeManager's and the physics' ms, a
    // float), and in whole microseconds (truncated: 15151 at 66 Hz; the
    // schedulers' tick).
    constexpr double TICK_SECONDS = 1.0 / TICK_RATE;

    // Step GAP (protocol 44): a member's own ball after one tick the server
    // stepped with a substitute for its input (NaN: no body), and the most
    // such ticks a resync state carries, the last ones before its S.
    struct own_place {
        float x = 0.0f, y = 0.0f, z = 0.0f;
    };
    constexpr size_t kMaxOwnPath = 5 * TICK_RATE;
    constexpr double TICK_MS = 1000.0 / TICK_RATE;
    constexpr double TICK_MICROS = 1000000.0 / TICK_RATE;
    constexpr float TICK_DELTA_MS = 1000.0f / TICK_RATE;
    constexpr std::chrono::microseconds TICK_DURATION{1000000 / TICK_RATE};
    // The rollback history's default length (rollback_thresholds::history_ticks):
    // two 48-tick resim windows (rollback.hpp says why), a record count rather
    // than a duration.  The server reads it for a client's resync reach.
    constexpr size_t ROLLBACK_HISTORY_TICKS = 96;

    // session_snapshot_msg::body_state::flags bits.
    constexpr uint8_t BODY_FLAG_SIMULATED         = 1u << 0;
    constexpr uint8_t BODY_FLAG_COLLISION_ENABLED = 1u << 1;

    // session_event_msg Physicalize `flags` bits.  SPAWN: the retail script
    // physicalized the ball at the level's current resetpoint
    // (CurrentLevel[0,3]) - a spawn or a respawn, not a trafo - so the
    // session's spawn impulse applies (design 9.10, session/spawn_impulse.hpp).
    constexpr uint8_t PHYSICALIZE_FLAG_SPAWN = 1u << 0;

    // session_event_msg `state` bits (protocol 9, late-player design 3.1-3.2),
    // set by the server only; a client sends 0.  MOVED: the server applies the
    // event later than its origin (tick > origin_tick), because it arrived
    // after the session had passed its stamp.  SUPERSEDED: a birth overtaken
    // by a newer accepted Physicalize or Unphysicalize of the same player; it
    // is never applied and goes to its owner only.  REJECTED: the server
    // refused the event (a malformed recipe, plan step 18); owner only.
    constexpr uint8_t EVENT_STATE_MOVED      = 1u << 0;
    constexpr uint8_t EVENT_STATE_SUPERSEDED = 1u << 1;
    constexpr uint8_t EVENT_STATE_REJECTED   = 1u << 2;
    constexpr uint8_t EVENT_STATE_KNOWN = EVENT_STATE_MOVED | EVENT_STATE_SUPERSEDED | EVENT_STATE_REJECTED;

    // session_start_msg::players entry: one member's spawn assignment.
    struct player_entry {
        uint32_t id = 0;
        uint8_t join_order = 0;
        uint8_t ball_type = 0;
        float spawn_position[3] = {};
        float spawn_rotation[4] = {};
        // Protocol 18 (world-agreement-gaps-design.md 2.7, step M1): which
        // of the player's lives in this session the entry is - the server's
        // count of its adds, from 1.  0 only in an entry a test builds.
        uint16_t life = 0;
    };

    // session_member_msg::kind (protocol 18).
    constexpr uint8_t MEMBER_ADDED = 1;
    constexpr uint8_t MEMBER_REMOVED = 2;

    // session_input_msg per-tick sample.
    struct input_frame {
        uint8_t keys = 0;
        float cam_right[3] = {};
        float cam_up[3] = {};
        float cam_dir[3] = {};
        uint8_t ball_type = 0;
        uint8_t flags = 0;
    };

    // Physicalize payload of session_event_msg: everything OnPhysicalize
    // reports about a ball's physics setup (design doc 8.1).
    struct ball_recipe {
        struct sphere {
            float center[3] = {};
            float radius = 0.f;
        };

        bool fixed = false;
        float friction = 0.f;
        float elasticity = 0.f;
        float mass = 0.f;
        bool start_frozen = false;
        bool enable_collision = true;
        bool calc_mass_center = false;
        float linear_damp = 0.f;
        float rot_damp = 0.f;
        float mass_center[3] = {};
        std::string collision_surface;             // <= MAX_NAME
        std::vector<std::string> convex_meshes;     // <= MAX_CONVEX, each <= MAX_NAME
        std::vector<sphere> balls;                  // <= MAX_CONVEX
        std::vector<std::string> concave_meshes;    // <= MAX_CONVEX, each <= MAX_NAME
    };

    // session_snapshot_msg per-body row. Position/rotation are double
    // precision because the IVP core's pose is itself double precision
    // (velocity is single precision); mirroring/correction must write these
    // back bit-for-bit.
    struct body_state {
        body_kind kind = body_kind::Ball;
        uint32_t owner = 0;      // ball: player id; mechanism: dictionary index
        std::string name;        // <= MAX_NAME; wire presence depends on `full` and `kind`
        double position[3] = {};
        double rotation[4] = {};
        float linear[3] = {};
        float angular[3] = {};
        uint8_t flags = 0;
    };
}

#endif //BALLANCEMMOSERVER_SESSION_HPP

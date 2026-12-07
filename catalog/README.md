# can-adjust routine catalog

Community-contributed diagnostic routines (brake bleed, EPB service mode,
resets, adaptations…) that a can-adjust device can run without a scan tool.
The apps download `index.json` from this folder and let you install routines
onto your device per vehicle.

## Contributing a routine

1. Record the procedure with your device in **Learn** mode while your scan tool
   performs it, review the steps in the app (or `canadjust compile`), and
   test the replay on the vehicle.
2. Export it as a **`.cadj` package** (app: *Share → Export package*; CLI:
   `bun can-adjust_app/packages/core/src/cli.ts package …`). Packages are signed
   with your author key (Ed25519). Keep that key: updates must be signed by it.
3. Add it under `routines/<make>/<short-slug>.cadj` with a manifest that has:
   * `description` — what the routine does and any preconditions
     (engine off, vehicle on a lift, brake fluid topped up…);
   * `make`, and `model` / `years` / `vin_pattern` where known.
4. Run `bun can-adjust_app/packages/core/src/cli.ts catalog index catalog` and
   commit the regenerated `index.json`.
5. Open a pull request. CI verifies every signature, every RTN1 image and that
   the index is current.

## Safety

* Routines flagged **`security_access`** stop at their SecurityAccess (0x27)
  step: the module issues a fresh seed each time, so a recorded key cannot be
  replayed. The apps say so before running.
* Routines flagged **`modifies_vehicle`** change module state. The device
  checks preconditions it can verify (stationary vehicle via PID 0x0D) and
  always returns touched modules to the default session when it stops.
* `verified: true` only means the package is signed by a key listed in
  `trusted-keys.json` (project maintainers). It is not a guarantee for your
  vehicle. You run routines at your own risk.

The `routines/simulated/` entries target the can-adjust simulator
(`can-adjust-sim`, `devkit-sim` firmware) and double as fixtures.

# Design review

issues · scope save · 1 must change, 1 should, 4 notes

## Must change

- **J6, J7, J8, J9: no manufacturer part number** (bom: J6, J7, J8, J9) Conn_01x09 Connector_Harwin:Harwin_M20-89009xx_1x09_P2.54mm_Horizontal has no MPN field, so it cannot be bought or assembled. Fix: Find the part (prefer the fab's basic or preferred parts: pcbparts jlc_search) and set the symbol's MPN field.

## Should

- **The fab's limits are not in the project's DRC rules** (fab: can-adjust.kicad_dru) DRC does not check the board against the fab: tracks, holes, rings and clearances the fab cannot make pass unseen. Fix: Call fab_profile with action "drc" (the Fab panel's Write): it writes the fab's section and keeps every rule of the project's own.

## Notes

- **Board setup minimum min_clearance is 0.0 mm, the fab's is 0.09 mm** (fab) Source: https://jlcpcb.com/capabilities/pcb-capabilities, read 2026-12-07. The fab's section in the DRC rules already checks it; raising the board setup's own minimum keeps it if the section is ever removed. Fix: The person applies it from the Fab panel (Apply); an agent names it, never changes the board setup itself.
- **Board setup minimum min_text_height is 0.8 mm, the fab's is 1.0 mm** (fab) Source: https://jlcpcb.com/capabilities/pcb-capabilities, read 2026-12-07. The fab's section in the DRC rules already checks it; raising the board setup's own minimum keeps it if the section is ever removed. Fix: The person applies it from the Fab panel (Apply); an agent names it, never changes the board setup itself.
- **Board setup minimum min_text_thickness is 0.08 mm, the fab's is 0.15 mm** (fab) Source: https://jlcpcb.com/capabilities/pcb-capabilities, read 2026-12-07. The fab's section in the DRC rules already checks it; raising the board setup's own minimum keeps it if the section is ever removed. Fix: The person applies it from the Fab panel (Apply); an agent names it, never changes the board setup itself.
- **No Gerber and drill files in mfg/ yet** (outputs) A buy thread exports them when it orders; nothing to check before. Fix: Export Gerbers and drill files into mfg/<date>/ (kicad-cli pcb export gerbers / drill).

## Not checked

- Fab options and board size: the board has no fab file (<name>.fab.json) to check
- BOM stock, lifecycle and the fab's library class: no stock data published for this BOM yet
- DRC and ERC: run beside the design (the Checks panel); a full review waits for them fresh
- Agent-judged checks (datasheets against footprints): on demand and before an order

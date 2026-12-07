# Goal
CAN adjuster that sits inline on a car's OBD-II port: male plug in, female socket out, two PCBs inside a CNC-machined two-piece enclosure.

# Parts
- can-adjust board (root KiCad project): CAN board + MCU board, panelised; to be ordered
- Enclosure (mech/can-adjust-enclosure.sc): two machined halves, horizontal seam; to be ordered

# Notes
- Front to rear: male OBD-II plug, CAN board and MCU board standing upright face to face (6.8 mm apart), female OBD-II socket. Boards held in grooves in both halves. Connectors are flat-cable OBD-II ends, cut and wired to the CAN board.
- OBD wires solder to back-side pads on the CAN board (J10 = CAN1, J11 = CAN2): pad 1 CAN_H, pad 2 CAN_L, pad 3 isolated CAN ground to OBD signal ground (pin 5). Battery (pin 16) goes to J1. Keep the pads well in from the board edge.
- Halves are milled from the seam side only (one setup each, plus counterbores from below).

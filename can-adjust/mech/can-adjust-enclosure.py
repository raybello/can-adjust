"""Two-piece CNC enclosure for the can-adjust boards + OBD-II pass-through.

Emits the SolidCraft command batch (JSON) that builds mech/can-adjust-enclosure.sc.
Every size is a design parameter, so tune the .sc with set_parameter; rerun this only
to change the structure.

Axes: X across, Y front(-) -> rear(+), Z up. The seam is the plane Z = 0.
Front to rear: male OBD-II plug, CAN board (PCB1), MCU board (PCB2, sunk pcb2_dz
lower), female OBD-II socket. Every pocket opens onto the seam face, so each half is
milled in one setup from the seam side (plus the screw counterbores from outside).
Vertical inside corners carry r_in (tool radius) - no undercuts.
"""
import json, sys

P = [  # name, expression
    ("pcb_w", "50 mm"), ("pcb_d", "23.4 mm"), ("pcb_t", "1.6 mm"), ("clr", "0.25 mm"),
    ("ledge", "1.5 mm"), ("clamp_w", "3 mm"), ("pcb2_dz", "3 mm"),
    ("comp_up", "12 mm"), ("comp_dn", "3 mm"), ("wire_dn", "5 mm"),
    ("cav_w", "66 mm"), ("side", "8 mm"), ("wall", "4 mm"),
    ("wire", "7 mm"), ("gap", "7 mm"),
    ("m_open_w", "41 mm"), ("m_open_h", "18 mm"), ("m_fl_w", "49 mm"), ("m_fl_h", "23 mm"), ("m_fl_d", "6 mm"),
    ("f_open_w", "45 mm"), ("f_open_h", "19 mm"), ("f_fl_w", "51 mm"), ("f_fl_h", "25 mm"), ("f_fl_d", "6 mm"),
    ("Ht", "16 mm"), ("Hb", "16 mm"), ("r_in", "2.5 mm"), ("r_out", "4 mm"), ("edge_ch", "1 mm"),
    ("shroud_l", "18 mm"), ("socket_l", "14 mm"), ("pcb_r", "2 mm"),
    ("W", "cav_w + 2*side"),
    ("L", "2*wall + m_fl_d + wire + 2*pcb_d + gap + wire + f_fl_d"),
]

yF = "(-L/2)"
y_mfl0 = f"({yF} + wall)"
y_mfl1 = f"({y_mfl0} + m_fl_d)"
y_p1a = f"({y_mfl1} + wire)"
y_p1b = f"({y_p1a} + pcb_d)"
y_p2a = f"({y_p1b} + gap)"
y_p2b = f"({y_p2a} + pcb_d)"
y_ffl0 = f"({y_p2b} + wire)"
y_ffl1 = "(L/2 - wall)"

cmds = [{"command": "parameters.add", "params": {"name": n, "expression": e}} for n, e in P]


def pocket(name, z, x0, y0, x1, y1, depth, up, op="cut", targets=None, r="r_in", body_name=None):
    cmds.append({"command": "sketch.create", "params": {"plane": "XY", "offset": z, "name": name + " sk"}})
    cmds.append({"command": "sketch.rectangle.rounded", "params": {"p0": [x0, y0], "p1": [x1, y1], "radius": r}})
    cmds.append({"command": "sketch.finish", "params": {}})
    ex = {"distance": depth, "direction": "positive" if up else "negative", "operation": op, "name": name}
    if targets:
        ex["targets"] = targets
    if body_name:
        ex["body_name"] = body_name
    cmds.append({"command": "solid.extrude", "params": ex})


T, B = ["Top"], ["Bottom"]
stage = sys.argv[1] if len(sys.argv) > 1 else "all"

if stage in ("all", "1"):
    pocket("Bottom half", "0 mm", "-W/2", "-L/2", "W/2", "L/2", "Hb", False, op="new", r="r_out", body_name="Bottom")
    pocket("Top half", "0 mm", "-W/2", "-L/2", "W/2", "L/2", "Ht", True, op="new", r="r_out", body_name="Top")

if stage in ("all", "2"):
    for half, up, tg in (("top", True, T), ("bot", False, B)):
        s = "" if up else "-"
        # connector shroud openings break out of the end walls; flange pockets capture the plugs
        pocket(f"Male opening {half}", "0 mm", "-m_open_w/2", f"{yF} - 2", "m_open_w/2", y_mfl1, "m_open_h/2", up, targets=tg)
        pocket(f"Male flange {half}", "0 mm", "-m_fl_w/2", y_mfl0, "m_fl_w/2", y_mfl1, "m_fl_h/2", up, targets=tg)
        pocket(f"Female opening {half}", "0 mm", "-f_open_w/2", y_ffl0, "f_open_w/2", "L/2 + 2", "f_open_h/2", up, targets=tg)
        pocket(f"Female flange {half}", "0 mm", "-f_fl_w/2", y_ffl0, "f_fl_w/2", y_ffl1, "f_fl_h/2", up, targets=tg)

if stage in ("all", "3"):
    # top half: wire zones, board pockets (inset by ledge in Y = clamp walls), side raceways
    # the wall between the boards stays solid; wires pass PCB1 -> PCB2 through the side raceways
    pocket("Wire front top", "0 mm", "-cav_w/2", y_mfl1, "cav_w/2", f"{y_p1a} + ledge - clamp_w", "comp_up", True, targets=T)
    pocket("Wire rear top", "0 mm", "-cav_w/2", f"{y_p2b} - ledge + clamp_w", "cav_w/2", y_ffl0, "comp_up", True, targets=T)
    pocket("PCB1 top", "0 mm", "-cav_w/2", f"{y_p1a} + ledge", "cav_w/2", f"{y_p1b} - ledge", "comp_up", True, targets=T)
    pocket("PCB2 top", "0 mm", "-cav_w/2", f"{y_p2a} + ledge", "cav_w/2", f"{y_p2b} - ledge", "comp_up", True, targets=T)
    pocket("Raceway R top", "0 mm", "pcb_w/2 + clr", y_mfl1, "cav_w/2", y_ffl0, "comp_up", True, targets=T)
    pocket("Raceway L top", "0 mm", "-cav_w/2", y_mfl1, "-pcb_w/2 - clr", y_ffl0, "comp_up", True, targets=T)

if stage in ("all", "4"):
    # bottom half: wire zones, board seats, under-board clearance (leaves the ledge)
    pocket("Wire front bot", "0 mm", "-cav_w/2", y_mfl1, "cav_w/2", f"{y_p1a} - clr", "wire_dn", False, targets=B)
    pocket("Wire mid bot", "0 mm", "-cav_w/2", f"{y_p1b} + clr", "cav_w/2", f"{y_p2a} - clr", "wire_dn", False, targets=B)
    pocket("Wire rear bot", "0 mm", "-cav_w/2", f"{y_p2b} + clr", "cav_w/2", y_ffl0, "wire_dn", False, targets=B)
    pocket("PCB1 seat", "0 mm", "-pcb_w/2 - clr", f"{y_p1a} - clr", "pcb_w/2 + clr", f"{y_p1b} + clr", "pcb_t", False, targets=B)
    pocket("PCB1 under", "-pcb_t", "-pcb_w/2 + ledge", f"{y_p1a} + ledge", "pcb_w/2 - ledge", f"{y_p1b} - ledge", "comp_dn", False, targets=B)
    pocket("PCB2 seat", "0 mm", "-pcb_w/2 - clr", f"{y_p2a} - clr", "pcb_w/2 + clr", f"{y_p2b} + clr", "pcb2_dz + pcb_t", False, targets=B)
    pocket("PCB2 under", "-pcb2_dz - pcb_t", "-pcb_w/2 + ledge", f"{y_p2a} + ledge", "pcb_w/2 - ledge", f"{y_p2b} - ledge", "comp_dn", False, targets=B)

if stage in ("all", "5"):
    # tongues on the top half reach down pcb2_dz to clamp the sunk PCB2 (and key the halves)
    pocket("PCB2 clamp front", "0 mm", "-pcb_w/2", f"{y_p2a} - clr + 0.15", "pcb_w/2", f"{y_p2a} + ledge", "pcb2_dz", False, op="join", targets=T, r="0.5 mm")
    pocket("PCB2 clamp rear", "0 mm", "-pcb_w/2", f"{y_p2b} - ledge", "pcb_w/2", f"{y_p2b} + clr - 0.15", "pcb2_dz", False, op="join", targets=T, r="0.5 mm")

if stage in ("all", "6"):
    # 4x M3: clearance + counterbore from the bottom face, tap drill in the top half
    xs = "cav_w/2 + side/2"
    yc1 = f"({y_p1a} + pcb_d/2)"
    def cyl(name, d, z, h, tg):
        cmds.append({"command": "solid.cylinder", "params": {"diameter": d, "height": h, "base": [xs, yc1, z], "operation": "cut", "targets": tg, "name": name}})
    cyl("Screw clear", "3.4 mm", "-Hb - 1", "Hb + 1", B)
    cyl("Screw cbore", "6.5 mm", "-Hb - 1", "4.5 mm", B)
    cyl("Screw tap", "2.5 mm", "0 mm", "10 mm", T)
    cmds.append({"command": "solid.pattern.rectangular", "params": {
        "features": ["Screw clear", "Screw cbore", "Screw tap"],
        "dir1": [-1, 0, 0], "count1": 2, "spacing1": "2*(cav_w/2 + side/2)",
        "dir2": [0, 1, 0], "count2": 2, "spacing2": "pcb_d + gap", "name": "Screws"}})

if stage in ("all", "7"):
    # outside rim chamfers (picks at the default size; one pick takes the rounded rim)
    cmds.append({"command": "solid.chamfer", "params": {"edges": [[0, 0, 0]], "distance": "edge_ch", "name": "Top rim chamfer"}})
    cmds.append({"command": "solid.chamfer", "params": {"edges": [[0, 0, 0]], "distance": "edge_ch", "name": "Bottom rim chamfer"}})
    cmds[-2]["params"]["edges"] = [[20, -43.9, 16]]
    cmds[-1]["params"]["edges"] = [[20, -43.9, -16]]

if stage in ("all", "8"):
    # stand-in models (separate bodies, not joined to the enclosure) - move them freely
    pocket("PCB1 model", "-pcb_t", "-pcb_w/2", y_p1a, "pcb_w/2", y_p1b, "pcb_t", True, op="new", r="pcb_r", body_name="PCB1 CAN")
    pocket("PCB2 model", "-pcb2_dz - pcb_t", "-pcb_w/2", y_p2a, "pcb_w/2", y_p2b, "pcb_t", True, op="new", r="pcb_r", body_name="PCB2 MCU")
    MO, FO = ["OBD male"], ["OBD female"]
    pocket("Male base", "-m_fl_h/2 + 0.3", "-m_fl_w/2 + 0.3", f"{y_mfl0} + 0.1", "m_fl_w/2 - 0.3", f"{y_mfl1} - 0.1", "m_fl_h - 0.6", True, op="new", r="2 mm", body_name="OBD male")
    pocket("Male shroud", "-m_open_h/2 + 0.5", "-m_open_w/2 + 0.5", f"{y_mfl0} + 0.1 - shroud_l", "m_open_w/2 - 0.5", f"{y_mfl0} + 0.1", "m_open_h - 1", True, op="join", r="2 mm", targets=MO)
    pocket("Male cable", "-2 mm", "-10 mm", f"{y_mfl1} - 0.1", "10 mm", f"{y_mfl1} + 4", "4 mm", True, op="join", r="1 mm", targets=MO)
    pocket("Female base", "-f_fl_h/2 + 0.3", "-f_fl_w/2 + 0.3", f"{y_ffl0} + 0.1", "f_fl_w/2 - 0.3", f"{y_ffl1} - 0.1", "f_fl_h - 0.6", True, op="new", r="2 mm", body_name="OBD female")
    pocket("Female socket", "-f_open_h/2 + 0.5", "-f_open_w/2 + 0.5", f"{y_ffl1} - 0.1", "f_open_w/2 - 0.5", f"{y_ffl1} - 0.1 + socket_l", "f_open_h - 1", True, op="join", r="2 mm", targets=FO)
    pocket("Female cable", "-2 mm", "-10 mm", f"{y_ffl0} - 4", "10 mm", f"{y_ffl0} + 0.1", "4 mm", True, op="join", r="1 mm", targets=FO)
    for bodies, col in ((["Top", "Bottom"], "#b8bcc4"), (["PCB1 CAN", "PCB2 MCU"], "#1f7a3a"), (["OBD male", "OBD female"], "#202226")):
        cmds.append({"command": "appearance.assign", "params": {"bodies": bodies, "color": col}})

json.dump({"commands": cmds if stage != "params" else cmds[:len(P)]}, sys.stdout, indent=1)

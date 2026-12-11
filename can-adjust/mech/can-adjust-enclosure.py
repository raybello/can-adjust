"""Two-piece CNC enclosure for the can-adjust boards + OBD-II pass-through.

Emits the SolidCraft command batch (JSON) that builds mech/can-adjust-enclosure.sc.
Every size is a design parameter, so tune the .sc with set_parameter; rerun this only
to change the structure.

Axes: X across, Y front(-) -> rear(+), Z up. The seam is the plane Z = 0.
Connectors (measured 2026-12-07): flat-cable OBD-II ends whose cable leaves the body's side,
so the bottom half carries a tab recess and a cable channel under each connector pocket that
turns the stripped wires back into the main cavity. Both halves are 20 mm so the seam is
centred; the cable jacket is stripped at the tab so the wires can turn in wire_bend.
Layout (the person's, 2026-12-06): male OBD-II plug at the front, the two PCBs standing
upright (board plane XZ) face to face in the middle, female OBD-II socket at the rear.
Each board is held by a groove in the floor of the bottom half and one in the ceiling
of the top half along its long edges; the groove ends locate it in X.
Every pocket opens onto the seam face, so each half is milled in one setup from the seam
side (plus the screw counterbores, rim chamfer and logo engraving from outside).
Vertical inside corners carry r_in (tool radius); the grooves need a 1.8 mm end mill.
The voltpak logo (traced outline in voltpak-logo.json, 50 mm wide) is engraved logo_d
into the top face.
"""
import json, os, sys

P = [  # name, expression
    # boards (upright, centred on Z = 0)
    ("pcb_w", "50 mm"), ("pcb_h", "23.4 mm"), ("pcb_t", "1.6 mm"), ("pcb_r", "2 mm"),
    ("pcb_gap", "6.8 mm"),            # face to face between the two boards
    ("groove", "1.5 mm"),             # how far each board edge sits in its groove
    ("clr", "0.25 mm"),
    # M3 threaded inserts, 6 mm long, glued (not heat-set) into the top half
    ("ins_od", "5 mm"), ("ins_l", "6 mm"), ("ins_gap", "0.1 mm"),  # knurl OD, length, glue gap per side
    # flat-cable OBD-II ends, measured 2026-12-07 (both ends the same moulding):
    # body 45.33 x 22.5 x 10.5 thick, nose 36.5 x 14.5; the 9.8 x 5.2 flat cable leaves the
    # body's long side (sideways, not backwards) through a ~2 mm strain-relief tab.
    ("obd_w", "45.33 mm"), ("obd_h", "22.5 mm"), ("obd_d", "10.5 mm"),
    ("nose_w", "36.5 mm"), ("nose_h", "14.5 mm"),
    ("tab_l", "20 mm"), ("tab_t", "2 mm"),           # strain-relief tab on the body's side
    ("cab_w", "9.8 mm"), ("cab_t", "5.2 mm"),
    ("obd_clr", "0.3 mm"),                           # fit clearance per side
    ("m_open_w", "nose_w + 2*obd_clr"), ("m_open_h", "nose_h + 2*obd_clr"),
    ("m_fl_w", "obd_w + 2*obd_clr"), ("m_fl_h", "obd_h + 2*obd_clr"), ("m_fl_d", "obd_d + obd_clr"),
    ("f_open_w", "nose_w + 2*obd_clr"), ("f_open_h", "nose_h + 2*obd_clr"),
    ("f_fl_w", "obd_w + 2*obd_clr"), ("f_fl_h", "obd_h + 2*obd_clr"), ("f_fl_d", "obd_d + obd_clr"),
    ("shroud_l", "12 mm"), ("socket_l", "12 mm"),   # nose length (stand-in models only, not measured)
    ("wire_bend", "3.5 mm"),                         # room under the tab for the stripped wires to turn
    ("cab_ch", "m_fl_h/2 + tab_t + obd_clr + wire_bend"),  # cable channel depth below the seam
    ("wire_run", "6 mm"),                            # channel reach into the main cavity
    ("core_l", "41.8 mm"),            # rear face of male base pocket -> front face of female base pocket
    # shell
    ("side_gap", "5 mm"),               # board edge -> cavity side wall: J8/J9 right-angle pins overhang 3.6 mm
    ("cav_w", "pcb_w + 2*side_gap"), ("side", "3 mm"), ("wall", "4 mm"),
    ("Ht", "20 mm"), ("Hb", "Ht"), ("r_in", "2.5 mm"), ("r_out", "4 mm"), ("edge_ch", "1 mm"),
    ("W", "cav_w + 2*side"),
    ("pcb_y", "(pcb_gap + pcb_t)/2"),  # board mid-plane distance from Y = 0
    ("cav_h", "pcb_h/2 - groove"),     # main cavity depth in each half
]

y_mfl1 = "(-core_l/2)"
y_mfl0 = "(-core_l/2 - m_fl_d)"
yF = "(-core_l/2 - m_fl_d - wall)"
y_ffl0 = "(core_l/2)"
y_ffl1 = "(core_l/2 + f_fl_d)"
yR = "(core_l/2 + f_fl_d + wall)"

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

# 1. the two halves
pocket("Bottom half", "0 mm", "-W/2", yF, "W/2", yR, "Hb", False, op="new", r="r_out", body_name="Bottom")
pocket("Top half", "0 mm", "-W/2", yF, "W/2", yR, "Ht", True, op="new", r="r_out", body_name="Top")

# 2. connector pockets and the main cavity, mirrored in both halves
for half, up, tg in (("top", True, T), ("bot", False, B)):
    # shroud/socket openings break out of the end walls; base pockets capture the plugs
    pocket(f"Male opening {half}", "0 mm", "-m_open_w/2", f"{yF} - 2", "m_open_w/2", y_mfl1, "m_open_h/2", up, targets=tg)
    pocket(f"Male base {half}", "0 mm", "-m_fl_w/2", y_mfl0, "m_fl_w/2", y_mfl1, "m_fl_h/2", up, targets=tg)
    pocket(f"Female opening {half}", "0 mm", "-f_open_w/2", y_ffl0, "f_open_w/2", f"{yR} + 2", "f_open_h/2", up, targets=tg)
    pocket(f"Female base {half}", "0 mm", "-f_fl_w/2", y_ffl0, "f_fl_w/2", y_ffl1, "f_fl_h/2", up, targets=tg)
    # main cavity between the connector bases: boards, wiring, side headers
    pocket(f"Cavity {half}", "0 mm", "-cav_w/2", y_mfl1, "cav_w/2", y_ffl0, "cav_h", up, targets=tg)

# 2b. bottom half only: the cable leaves each connector body downward through its tab, then turns
# back toward the boards in a channel under the base pocket that opens into the main cavity
for nm, y0, y1 in (("Male", y_mfl0, f"{y_mfl1} + wire_run"), ("Female", f"{y_ffl0} - wire_run", y_ffl1)):
    # corners r 2 mm so a 1/8" (3.175 mm) end mill (the Carvera Air's standard bits) can cut them
    pocket(f"{nm} tab recess", "0 mm", "-tab_l/2 - 1.5 mm", y_mfl0 if nm == "Male" else y_ffl0,
           "tab_l/2 + 1.5 mm", y_mfl1 if nm == "Male" else y_ffl1, "m_fl_h/2 + tab_t + obd_clr", False, targets=B, r="2 mm")
    pocket(f"{nm} cable channel", "0 mm", "-cab_w/2 - obd_clr", y0, "cab_w/2 + obd_clr", y1, "cab_ch", False, targets=B)

# 3. board grooves: `groove` deep into floor/ceiling past the cavity; closed ends locate X
for half, up, tg in (("top", True, T), ("bot", False, B)):
    for n, yc in (("PCB1", "(-pcb_y)"), ("PCB2", "pcb_y")):
        pocket(f"{n} groove {half}", "0 mm", "-pcb_w/2 - clr", f"{yc} - pcb_t/2 - clr", "pcb_w/2 + clr",
               f"{yc} + pcb_t/2 + clr", "pcb_h/2 + clr", up, targets=tg, r="0.9 mm")

# 4. 4x M3: clearance + counterbore from the bottom face; in the top half a slip-fit bore for an
# M3 x 6 threaded insert glued in with epoxy (the block is machined epoxy, so no heat-setting),
# with a lead-in step at the seam for starting the insert and taking glue squeeze-out. The screws sit
# in the solid corners beside the connector pockets so the side walls can stay thin
xs, ys = "(m_fl_w/2 + W/2)/2", "(-core_l/2 - m_fl_d/2)"
def cyl(name, d, z, h, tg):
    cmds.append({"command": "solid.cylinder", "params": {"diameter": d, "height": h, "base": [xs, ys, z], "operation": "cut", "targets": tg, "name": name}})
cyl("Screw clear", "3.4 mm", "-Hb - 1", "Hb + 1", B)
cyl("Screw cbore", "6.5 mm", "-Hb - 1", "4.5 mm", B)
cyl("Insert bore", "ins_od + 2*ins_gap", "0 mm", "ins_l + 1 mm", T)
cyl("Insert lead-in", "ins_od + 2*ins_gap + 0.8 mm", "0 mm", "0.4 mm", T)
cmds.append({"command": "solid.pattern.rectangular", "params": {
    "features": ["Screw clear", "Screw cbore", "Insert bore", "Insert lead-in"],
    "dir1": [-1, 0, 0], "count1": 2, "spacing1": "m_fl_w/2 + W/2",
    "dir2": [0, 1, 0], "count2": 2, "spacing2": "core_l + m_fl_d", "name": "Screws"}})

# 5. outside rim chamfers: a pick on the side face's rim takes the whole rounded rim
cmds.append({"command": "solid.chamfer", "params": {"edges": [[33, 0, 20]], "distance": "edge_ch", "name": "Top rim chamfer"}})
cmds.append({"command": "solid.chamfer", "params": {"edges": [[33, 0, -20]], "distance": "edge_ch", "name": "Bottom rim chamfer"}})

# 6. stand-in models (separate bodies, not joined to the enclosure)
for n, yc, body in (("PCB1", "(-pcb_y)", "PCB1 CAN"), ("PCB2", "pcb_y", "PCB2 MCU")):
    # XZ plane: sketch x = X, sketch y = -Z, normal +Y
    cmds.append({"command": "sketch.create", "params": {"plane": "XZ", "offset": f"{yc} - pcb_t/2", "name": f"{n} model sk"}})
    cmds.append({"command": "sketch.rectangle.rounded", "params": {"p0": ["-pcb_w/2", "-pcb_h/2"], "p1": ["pcb_w/2", "pcb_h/2"], "radius": "pcb_r"}})
    cmds.append({"command": "sketch.finish", "params": {}})
    cmds.append({"command": "solid.extrude", "params": {"distance": "pcb_t", "operation": "new", "name": f"{n} model", "body_name": body}})
MO, FO = ["OBD male"], ["OBD female"]
# connector stand-ins: body, nose out through the end wall, side tab and cable stub going down
for nm, b0, b1, n0, n1, body, nose in (
        ("Male", f"{y_mfl0} + 0.15", f"{y_mfl0} + 0.15 + obd_d", f"{y_mfl0} + 0.15 - shroud_l", f"{y_mfl0} + 0.15", "OBD male", "Male shroud"),
        ("Female", f"{y_ffl1} - 0.15 - obd_d", f"{y_ffl1} - 0.15", f"{y_ffl1} - 0.15", f"{y_ffl1} - 0.15 + socket_l", "OBD female", "Female socket")):
    tg = [body]
    pocket(f"{nm} base model", "-obd_h/2", "-obd_w/2", b0, "obd_w/2", b1, "obd_h", True, op="new", r="2 mm", body_name=body)
    pocket(nose, "-nose_h/2", "-nose_w/2", n0, "nose_w/2", n1, "nose_h", True, op="join", r="2 mm", targets=tg)
    pocket(f"{nm} tab", "-obd_h/2 + 0.05", "-tab_l/2", b0, "tab_l/2", b1, "tab_t + 0.05", False, op="join", r="1 mm", targets=tg)
    yc = f"(({b0}) + ({b1}))/2"
    pocket(f"{nm} cable", "-obd_h/2 - tab_t + 0.05", "-cab_w/2", f"{yc} - cab_t/2", "cab_w/2", f"{yc} + cab_t/2", "wire_bend - 0.5 mm", False, op="join", r="1 mm", targets=tg)
for bodies, col in ((["Top", "Bottom"], "#b8bcc4"), (["PCB1 CAN", "PCB2 MCU"], "#1f7a3a"), (["OBD male", "OBD female"], "#202226")):
    cmds.append({"command": "appearance.assign", "params": {"bodies": bodies, "color": col}})

# 7. logo engraved into the top face (outline loops in mm, centred on the origin, reads from the top)
logo = json.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "voltpak-logo.json")))
cmds.append({"command": "parameters.add", "params": {"name": "logo_d", "expression": "1 mm"}})
cmds.append({"command": "sketch.create", "params": {"plane": "XY", "offset": "Ht", "name": "Logo sk"}})
for loop in logo["loops"]:
    cmds.append({"command": "sketch.line", "params": {"points": [[round(x, 2), round(y, 2)] for x, y in loop], "closed": True}})
cmds.append({"command": "sketch.finish", "params": {}})
cmds.append({"command": "solid.extrude", "params": {"distance": "logo_d", "direction": "negative", "operation": "cut", "targets": T, "name": "Logo engrave"}})

json.dump({"commands": cmds}, sys.stdout, indent=1)

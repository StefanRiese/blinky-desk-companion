// Blinky case in the shape of a HomePod mini: a flattened sphere with a mesh-like pattern.
// The round display sits in a flat facet on the upper front, leaning back (see tilt).
// Two printed parts: the shell and a bottom plate. Print the shell on its flat open
// bottom (supports under the display facet), the plate flat.
// Export: openscad -D 'part="shell"' -o homepod_shell.stl homepod_case.scad
//         openscad -D 'part="plate"' -o homepod_plate.stl homepod_case.scad
// All sizes are in mm. CHECK board_d and board_t against your board before printing.

part = "shell";          // "shell", "plate" or "preview"
mesh_on = true;          // false renders much faster, for checking the shape

// Outside shape (the real HomePod mini is 98 x 84).
body_d    = 98;
body_h    = 80;          // height after cutting the flat bottom
squash    = 0.90;        // sphere height / width
wall      = 2.4;

// Board (Waveshare AMOLED-1.75). Measure yours and change these.
board_d   = 47.5;        // round PCB outer diameter
board_t   = 5.0;         // PCB + display + glass thickness at the edge
window_d  = 44.0;        // visible display opening
tilt      = 55;          // how far the face leans forward from the top: 0 = on top, 90 = upright
fit       = 0.3;         // clearance

// Bottom plate and screws.
plate_t   = 3;
screw_d   = 2.6;         // pilot hole for M3 self-tapping screws
boss_d    = 7;
boss_r    = 20;          // radius of the screw circle (the flat bottom is about 57 mm wide)

// USB-C opening at the back, near the bottom.
usb_w = 10; usb_h = 4; usb_z = 9;

$fn = 72;

R  = body_d / 2;
cut_z = -(R * squash) + (R * squash * 2 - body_h);   // z of the flat bottom plane (negative)
// Centre of the display facet: on the front (-Y) of the dome, face_depth below the outer
// surface. 10 mm makes a flat disc about 62 mm wide, enough for the board and a bezel.
face_depth = 10;
face_c = [0, -(R - face_depth) * sin(tilt), (R * squash - face_depth) * cos(tilt)];

module outer()  { scale([1, 1, squash]) sphere(r = R); }
module inner()  { scale([1, 1, squash]) sphere(r = R - wall); }
module lower_half_space(z) { translate([-200, -200, -200]) cube([400, 400, 200 + z]); }
module body_outer() { difference() { outer(); lower_half_space(cut_z); } }
module body_inner() { difference() { inner(); lower_half_space(cut_z - 1); } }

// Frame of the display face: local +Z points out of the display, to the front and up.
module face_frame() {
    translate(face_c) rotate([tilt, 0, 0]) children();
}

// Mesh: rings of small round holes through the lower body, pointing along the sphere normal.
module mesh() {
    hole = 1.7;
    for (r = [0 : 13]) {
        phi = 30 + r * 5.5;                     // angle down from the top
        z = cos(phi) * R * squash;
        rad = sin(phi) * R;
        if (z > cut_z + 9) {
            n = floor(2 * PI * rad / 4.4);
            for (i = [0 : n - 1]) {
                a = (i + (r % 2) * 0.5) * 360 / n;
                if (!(a > 60 && a < 120 && z < cut_z + 24)                 // keep the back clear for USB
                    && norm([rad * cos(a), rad * sin(a), z] - face_c) > board_d / 2 + 9)  // and the display
                    translate([rad * cos(a), rad * sin(a), z])
                        rotate([0, phi, a]) translate([0, 0, -8]) cylinder(d = hole, h = 16, $fn = 12);
            }
        }
    }
}

module shell() {
    difference() {
        union() {
            difference() { body_outer(); body_inner(); }
            // collar around the board, behind the facet
            intersection() {
                outer();
                face_frame() translate([0, 0, -1.2 - board_t - 2.4])
                    cylinder(d = board_d + 2 * fit + 5, h = board_t + 3.6);
            }
        }
        face_frame() {
            translate([0, 0, 0]) cylinder(d = board_d + 14, h = 40);            // flat facet
            translate([0, 0, -10]) cylinder(d = window_d, h = 20);              // display window
            translate([0, 0, -1.2 - board_t]) cylinder(d = board_d + 2 * fit, h = board_t); // board pocket
            translate([0, 0, -1.2 - board_t - 5]) cylinder(d = board_d - 6, h = 5.1);     // cable room
        }
        if (mesh_on) mesh();
        // USB-C
        translate([-usb_w / 2, R - 10, cut_z + usb_z - usb_h / 2]) cube([usb_w, 14, usb_h]);
    }
    // screw bosses for the plate
    for (a = [45, 135, 225, 315])
        translate([boss_r * cos(a), boss_r * sin(a), cut_z])
            difference() {
                cylinder(d = boss_d, h = 10);
                translate([0, 0, 2]) cylinder(d = screw_d, h = 10);
            }
}

module plate() {
    base_r = R * sqrt(1 - pow(cut_z / (R * squash), 2));   // outer radius at the cut
    difference() {
        union() {
            cylinder(r = base_r - 0.4, h = plate_t);
        }
        for (a = [45, 135, 225, 315])
            translate([boss_r * cos(a), boss_r * sin(a), -1])
                cylinder(d = 3.4, h = plate_t + 2);
        // sensor vent slots (the SHT40 on a cable sits above them)
        for (i = [-2 : 2]) translate([i * 6 - 1, -10, -1]) cube([2, 20, plate_t + 2]);
    }
}

if (part == "shell") {
    // printed with the flat bottom down: the mesh holes are near-vertical, the dome needs supports only under the facet
    translate([0, 0, -cut_z]) shell();
} else if (part == "plate") plate();
else { shell(); color("gray") translate([0, 0, cut_z - plate_t - 2]) plate(); }

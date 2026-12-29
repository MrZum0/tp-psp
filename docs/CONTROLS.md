# Twilight Princess PSP — Complete Controls Guide

Because the Sony PSP has **one analog nub** and **two shoulder buttons** (`L`/`R`) compared to the Nintendo GameCube controller's two sticks, `Z` button, and analog triggers, `tp-psp` maps every *Twilight Princess* action ergonomically onto the PSP and bundles an editable `controls.ini` (modeled on `z2442/oot-PSP`).

---

## Visual PSP Controller Layout

```text
  [ L Trigger: Z-Target / Center Cam ]          [ R Trigger: Shield / Crouch ]
  +--------------------------------------------------------------------------+
  |                                                                          |
  |      [ Up ]  Camera Up / 1st-Person                       ( /\ : Y )     |
  |   [Lt]    [Rt]  Camera Orbit L/R     +----------------+  ( [] : X )      |
  |     [ Down ]  Camera Down            |  480 x 272 PSP |    ( O : B )     |
  |                                      |    TWILIGHT    |  ( X : A )       |
  |    ( Analog )  Move / Aim            |    PRINCESS    |                  |
  |     Main Stick                       +----------------+                  |
  |                                    [Select: Z/Midna] [Start: Pause/Map]  |
  +--------------------------------------------------------------------------+
          Hold [Select] + [D-Pad] = GameCube D-Pad (Map / Midna Hints)
          Press [Start] + [Select] = Toggle Live PSP Performance HUD
```

---

## Default Button Mapping

| PSP Input | GameCube Button | Human Link | Wolf Link | Menus / Map |
|---|---|---|---|---|
| **Analog Nub** | Main Control Stick | Walk / Run / Aim Bow & Clawshot / Ride Epona | Run / Stalk / Aim Jump | Move Cursor |
| **Cross (`×`)** | `A` | Action / Talk / Open Chest / Roll / Climb / Mount | Dash / Jump / Midna Jump | Confirm / Select |
| **Circle (`○`)** | `B` | Sword Slash / Spin Attack / Put Away Item | Bite / Energy Field (`Hold`) | Cancel / Back |
| **Square (`□`)** | `X` | Equipped Item Slot X | Dig | Assign Item to `X` |
| **Triangle (`△`)** | `Y` | Equipped Item Slot Y | Wolf Sense (Twilight Vision) | Assign Item to `Y` |
| **L Trigger** | `L` (Full Press) | Z-Target Lock-On / Center Camera Behind Link | Lock-On / Midna Prompt | Rotate / Page Left |
| **R Trigger** | `R` (Full Press) | Hold Shield / Crouch / Crawl | Crouch / Slow Stalk | Page Right |
| **Select** | `Z` | Call Midna / Context Hints | Midna Talk / Transform Menu | Map / Help |
| **Start** | `Start` | Pause / Inventory / Collection / Save | Pause / Collection / Save | Close Menu |
| **D-Pad** | C-Stick *(default)* | Free Camera Orbit (Left/Right/Up/Down) | Free Camera Orbit | Quick Scroll |
| **`Select` + D-Pad** | GameCube D-Pad | Minimap Toggle / Quick Midna Shortcuts | Minimap / Midna Shortcuts | D-Pad Navigation |

---

## Mastering Single-Stick Camera & Combat on PSP

### Camera Control
- **Orbit Camera:** Tap or hold the **PSP D-Pad** (`Left`/`Right`/`Up`/`Down`) to smoothly rotate and pitch the camera (emulates the GameCube C-Stick).
- **Snap Behind Link:** Quickly tap **L Trigger** when no enemy is locked to snap the camera immediately behind Link's back.
- **First-Person Look & Aiming:** Stand still and press **D-Pad Up**, or ready the Bow, Slingshot, Gale Boomerang, or Clawshot with `□`/`△`, then aim smoothly with the **Analog Nub**.
- **GameCube D-Pad Mode:** Hold **Select** while pressing the **D-Pad** to send original GameCube D-Pad directions (for toggling the HUD minimap or Midna shortcuts). If you prefer the D-Pad to always act as the GameCube D-Pad, set `dpad_camera = 0` in `controls.ini` (or toggle it inside the **Controls Guide & Remapper** tab of the desktop Porter app).

### Combat & Hidden Skills
- **Target & Dodge:** Hold **L Trigger**, tilt the **Analog Nub** left/right/back, and press **Cross (`×`)** for side-hops and backflips.
- **Jump Attack:** Hold **L Trigger** and press **Cross (`×`)** while tilting forward.
- **Spin Attack:** Hold **Circle (`○`)** until the blade glows, then release — or spin the Analog Nub 360° and tap **Circle (`○`)**.
- **Shield Attack:** Hold **L Trigger** + **R Trigger** and press **Cross (`×`)** (once learned from the Hero's Shade).
- **Ending Blow:** While locked onto a downed enemy with **L Trigger**, press **Cross (`×`)** when the prompt appears.

### Wolf Link & Midna
- **Twilight Senses:** Tap **Triangle (`△`)** to reveal spirits, scent trails, and dig spots.
- **Midna's Shadow Attack:** Hold **Circle (`○`)** to expand the dark energy ring around nearby enemies, then release to strike them all simultaneously.
- **Digging:** Press **Square (`□`)** over glowing dig spots or under fences.
- **Midna Jumps:** Lock onto a glowing Midna jump target with **L Trigger** and press **Cross (`×`)**.

---

## PSP System Shortcuts

| Combo | Action |
|---|---|
| **`Start` + `Select`** | Toggle live on-screen PSP Performance HUD (FPS, GX draw calls, vertex count, GU state skips, texture cache hits/misses, eDRAM free KiB) |
| **`HOME` / PS Button** | Open Sony PSP system menu / cleanly exit back to XMB |

---

## Customizing `controls.ini`

You can customize every binding visually inside the **Controls Guide** tab of the **Twilight Princess PSP Porter** desktop app (macOS, Linux, or Windows), or edit `PSP/GAME/TP_PSP/controls.ini` directly on your Memory Stick:

```ini
# Valid GameCube actions: A, B, X, Y, L, R, Z, Start
cross = A
circle = B
square = X
triangle = Y
ltrigger = L
rtrigger = R
select = Z
start = Start

# Circular analog deadzone (0..64; higher values reduce stick drift on older PSPs)
deadzone = 18

# 1 = D-Pad controls C-Stick camera (Select + D-Pad = GC D-Pad)
# 0 = D-Pad maps directly to GC D-Pad
dpad_camera = 1
invert_cam_x = 0
invert_cam_y = 0
```

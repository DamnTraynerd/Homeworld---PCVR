# Homeworld: Unbound — Windows PC VR build changelog

An unofficial Windows PC VR build of Homeworld: Unbound, built on Unbound 0.14.
The version shows in the window title, at the bottom right of the main menu
("Unbound 0.14 PCVR 0.36"), and in the log at start-up.

Every version is tagged `pcvr-<version>` in the source history.

## 0.36 — pauses when you step away, quick save, left-handed fixes
- **The game pauses when you open the SteamVR dashboard or take the headset
  off.** The battle used to carry on without you. It stays paused until you
  resume it; in a cutscene, or the first moments of a mission, it pauses as
  soon as the game allows.
- **Quick save on the tablet** (Orders tab). Homeworld's own quick save was
  on the keyboard only (Shift+F6). It keeps one save, "Quick Save", under
  Load Game. A quick save no longer un-pauses a paused game. The game still
  saves by itself at the start of each mission.
- **Left-handed mode on Quest, Vive and WMR controllers.** Quest: the left
  grip was both "add to selection" and guard; guard is now on the right grip
  when left-handed. Vive and WMR: add to selection had no button; it is the
  right grip. Vive: the trackpad click pauses, as it does right-handed.
- **The right game speed.** The game's clock was rounded, so everything,
  cutscenes included, ran about 4% fast. It now runs at Homeworld's own
  speed.
- **A welcome card** the first time a new player reaches a battle: where the
  tablet is, how to select, and that the Help tab lists every button.
- **D-pad names** on the Help tab and controller cards keep their direction
  ("D-Pad Left", where it could be cut to "D-Pad").
- The PAUSED banner names your own pause button.

## 0.35 — same feel at any refresh rate, guard from the tablet, text fixes
- **Panel glides take the same time at any refresh rate.** The tablet,
  managers and HUD glided back into view at a speed tuned for the Quest's
  72 Hz, so at 90-144 Hz they moved up to twice as fast. Hand finger
  animation too. (The camera and move controls were already tuned on PC
  and are unchanged.)
- **Guard on the tablet.** Orders tab -> Guard, then point at a ship of
  yours and pull the trigger (drag for a box). For controllers with no
  guard button (Vive and WMR by default); B, a second tap or 15 seconds
  unused cancels it. The Help tab points there when guard has no button.
- **Text cut to length.** Text drawn with a length limit was drawn whole:
  a multi-line cutscene text card could draw all its remaining lines on
  each line, and typing a long name in a text box (save games) ran past
  the box's edge. Fixed at the source.

## 0.34.1 — small fixes
- **Pause says when it can't.** At the start of a mission and in parts of
  the training the game ignores its pause key; the pause button used to
  buzz as if it had worked. Now it gives a light buzz and the HUD says
  "Can't pause right now".
- **Pause works while holding the add-to-selection grip** (the game
  ignored its pause key with Shift held).
- **Quest: guard is on the left grip** by default (the grip was unused).
- **Shorter button names** on the Help tab and controller cards when
  SteamVR gives long ones ("Left Index Controller Trigger" -> "Trigger").
- The Help tab points to the tablet for special ability (Orders tab) and
  groups (Ships tab) when they have no button.
- Code comments brought up to date with the new layouts.

## 0.34 — every controller gets every command; change any button
- **Layouts for Quest, Index, Vive and Windows Mixed Reality controllers.**
  Until now everything beyond the basics (sensor view, attack, pause,
  special ability, groups, guard) was laid out for the Steam Frame only;
  on other controllers the sensor view couldn't be reached at all.
  - Quest: left X sensor view, left Y attack, left menu game menu; right A
    move, B cancel.
  - Index: left A sensor view, left B attack; the left trackpad is a
    four-way pad (up pause, down special ability, left next group, right
    game menu); a firm squeeze of the right trackpad is guard.
  - Vive wands: left trackpad click pauses (hold: focus), left grip
    sensor view, left menu game menu; right trackpad orders, right menu
    cancels.
  - Windows Mixed Reality: left trackpad click sensor view, left grip
    attack, left menu game menu; right trackpad orders, right menu cancels.
  - Steam Frame: unchanged.
- **Change any button in SteamVR.** Settings -> Controllers -> Manage
  Controller Bindings -> Homeworld. Every command is listed by what it
  does ("Sensor view", "Special ability", "Cancel / back / skip cutscene /
  game menu"...), and the buttons that do one thing - pause, special
  ability, groups, sensor view, attack, guard - now work from either hand,
  wherever you put them.
- **The Help tab and the controller cards show your real buttons**, read
  back from SteamVR and updated within a few seconds of a change, with
  "not bound" where a command has no button. The Help tab ends with how to
  change them.
- homeworld-log.txt lists which button each command is on.

## 0.33.4 — hyperspace window, cutscene detail
- **Ships come through the hyperspace window properly again.** Arriving
  and leaving, the part of a ship that hasn't passed through the window is
  hidden, as in the original game. Since smooth lighting (0.26) the hull
  shader ignored the game's clip plane, so with any Hull lighting other
  than Classic the whole ship showed from the start and the window just
  slid over it.
- **Cutscenes in full detail.** Ships were picked their detail level from
  where your head had been in the battle before the cutscene, which the
  cutscene camera is usually nowhere near, so they showed their simplest
  models. Cutscenes now always draw full detail, and sound and sparks
  follow the cutscene camera while it plays.

## 0.33.3 — fixes from a full review
- **No slowdown in long campaigns.** When a damaged ship was destroyed its
  battle-damage record stayed behind; over a long campaign they filled the
  table, and every undamaged ship then searched all of it, every frame.
  Records are now freed and the table tidied as ships die.
- **Smoother sparks.** They moved in steps with the game clock (about 64
  ticks a second) while the headset draws more often; they now move
  smoothly between ticks (and still stop when the game is paused).
- **Sparks and arcs judge distance from your head**, like the detail
  levels: leaning in to a burning ship shows them.
- **Texture filtering changes** mid-game are picked up by the ship models
  kept on the graphics card.
- **The PERF line's graphics-card time** no longer counts cutscene frames,
  which pulled the average down.
- **Right stick click** does nothing when the game refuses a focus (some
  tutorial steps), instead of re-framing the group.
- The non-VR (desktop and web) build compiles again.

## 0.33.2 — framing spread-out groups, no peeking past your sensors
- **Right stick click frames the whole selection.** Homeworld's focus
  dropped any ship more than 10 km from the group's average position - out
  of the selection itself - so a spread-out group lost ships and the view
  went to one cluster. Now every ship stays selected, and the view zooms
  out as needed to fit them all (about a metre across in front of you).
  Pressing again frames the group exactly, instead of diving into its
  middle. The left stick click (focus) does the same.
- **The click goes to the group even after gliding away.** It used to stay
  where the glide had left the view when the selection hadn't changed.
- **Zooming in from a wide framing is smooth**, instead of snapping back to
  the usual zoom-out limit.
- **Enemies outside your sensors stay hidden.** The original game's
  "always draw what's near the camera" allowance was measured from the
  camera's focus point, which in the headset can be glided far from your
  fleet or across the sensor map. It's now measured from your own and
  allied ships: an undetected enemy only shows within the original game's
  distance of one of them.

## 0.33.1 — steadier jumps and sensor map
- **Jumps keep the way you're facing.** Following a ship (right stick
  click, left trigger, focus box), going to the Mothership and leaving the
  sensor view used Homeworld's camera focus, which turns the camera to
  face a far-off target. In the headset that turned the whole battle
  around you, and over a session tilted the view toward edge-on. The view
  now slides to the new target and keeps your heading and tilt.
- **No more being thrown to a corner of the sensor map.** Every few
  seconds the game re-checked its camera focus and, finding the map had
  cleared it, re-focused on the fleet at the battle view's distance,
  snapping the map in to close range. That check now waits while the map
  is open, and the map holds its own zoom and centre if anything else
  moves the camera.
- **Gliding the map is steady at any zoom.** Zoomed right out, a short
  push used to cross half the map; glide speed is now capped by the map's
  size. The edge of the map no longer moves as you zoom, so zooming back
  in can't yank the view toward it.
- **The left stick always glides on the sensor map.** With the left laser
  over a ship icon, the zoom-toward-a-ship latch used to leave the stick
  doing nothing.
- **The sensor map sits lower** - about waist height and a little nearer -
  so you point down onto it instead of along it.
- **Steadier move aiming.** When the laser meets the movement plane at a
  shallow angle, the destination follows more smoothly instead of leaping,
  and on the sensor map it stays on the map.
- The log notes when a jump would have turned you ("jump kept your
  heading") and when the map had to be held.

## 0.33 — ship models on the graphics card
- **Ship models are kept on the graphics card.** The game used to send
  every triangle of every hull one vertex at a time, for each eye and again
  for the ink outlines and the shadow map. Each model part is now uploaded
  once and drawn with a handful of calls. Hulls, asteroids, textured parts,
  debris and shadows all use it. Pictures are pixel-for-pixel the same.
  (HW_NO_MESH_VBO=1 turns it off, for comparison.)
- **No more stall while pointing through the HUD.** Checking whether a
  laser is over interface or see-through space made the game wait for the
  graphics card every frame; that check now runs in the background.
- **No ink outlines on simplified ships.** Ships drawn with a simplified
  model are too small for their outline to show, so the second drawing
  for the outline is skipped.

## 0.32.1 — detail by on-screen size, Reduced effects, lighter small-craft damage
- **Ship detail follows what you can see.** In the headset each ship's
  model is picked by how big it looks from your head: full detail when it's
  large on screen, simpler models as it shrinks, the simplest when it's a
  few pixels. Leaning in close to a ship always brings full detail. This
  replaces the game's 1999 system, which went by distance from the game
  camera and cut detail further to stay near 2000 polygons a frame. (The
  "always full detail" setting had been saved off, so that old system was
  what you were getting.) Simpler models also pick simpler explosions and
  damage effects. The PERF line now shows how many ships are drawn at each
  level.
- **Effects: Full / Reduced** (tablet Display tab). Reduced halves how
  often an effect may repeat in a burst and the particles each one throws,
  and halves battle-damage sparks.
- **Fighters and corvettes** keep at most 4 damage marks and never spark or
  arc. Fighters never burn; corvettes only at 20% health or less, on at
  most 2 marks, and those fires go out if the corvette is repaired above
  20%. The game's own damage smoke on all ships is unchanged.

## 0.32 — performance, flicker, controls
- **Performance.** A GL error raised every frame by animated mesh effects
  (a shading change inside a triangle batch) is fixed, and with it tens of
  thousands of error lines a session in the log. The hull decal shader now
  works out each mark's projection once per ship rather than per pixel,
  skips marks a pixel isn't under, and takes at most the 24 nearest marks
  per hull part. Smoke from battle damage has a fleet-wide budget (about 8
  puffs a second), overlay error checks run only when debugging, and test
  switches are read once.
- **Performance line in the log.** Once a minute: frames, how many missed
  the headset's deadline, how long the game worked on each frame and how
  long the graphics card took to draw both eyes. Lines start with "PERF".
- **No more flicker from far-off ships.** Arcs, flashes and sparks scale
  with the ship's size on screen, fade in as it gets closer and are left
  off small, distant ships altogether.
- **Drag boxes are closer:** the select, attack, guard and focus boxes are
  drawn 0.65 m away instead of 1 m.
- **The A move tool never locks onto ships.** The ghost follows the laser
  freely; the trigger laser still snaps to small ships.
- **Zooming no longer switches views.** Zooming out doesn't open the sensor
  view and zooming in doesn't leave it; only Y does.
- **Zoom toward a ship with the left stick.** Point the left laser at a ship
  and push the left stick: up/down zooms in and out around that ship (a
  short buzz confirms it). Not on a ship, the stick glides as before. Which
  one happens is decided when you start each push.

## 0.31.1 — stronger electrical arcs
- Arcs on beam gouges are brighter, thicker and bluer, reach further, kink
  more and often fork like lightning. They crackle in bursts of 2-4, flicker
  while alive, and flash blue-white where they touch down with a few tiny
  sparks.
- A beam gouge that isn't burning still shorts out with a single arc every
  few seconds.

## 0.31 — damage by chance, varied aim points
- **Not every hit leaves a mark.** The chance grows with the weapon (guns
  least, missiles and heavy shells most), the size of the hit against the
  ship's toughness and how worn the ship already is; capital ships' armour
  shrugs off more. A gun hit on a fresh Mothership marks about 1 time in
  28, a missile on a frigate at 70% about 2 in 3. Hits landing on an
  existing mark still deepen it.
- **Fire and smoke by chance too.** Every 8 seconds each unrepaired mark may
  catch fire: never above 85% health, increasingly likely below that and
  near-certain for deep wounds below 25%. Fires burn 15-45 seconds, then go
  out (and may flare up again). Sparks and arcs come only from burning marks.
- **Ships aim at different parts of their targets.** Each attacker picks its
  own point on each enemy - on frigates and bigger, mostly the model's own
  hull points (gun mounts, damage points) - and moves to another every few
  seconds; ion beams sweep slowly across the hull, and missiles fly at their
  own point. Fighters and corvettes keep to the middle of what they shoot
  at. Tested in staged battles against the old centre aiming: hit rates for
  every pairing are within a point or two (e.g. fighters on frigates 91.9%
  before, 91.0% after; fighters on fighters 20.6% / 21.1%), beam damage
  the same. Friendly ships (docking, repairs, guarding) still use the centre.

## 0.30.1 — damage on the monitor, heavier sparks
- **Playing on the monitor** (no headset) now uses the Hull lighting
  setting too. It was always Classic there, so battle damage decals never
  showed - only the smoke and fire did.
- **Sparks are heavier**: slower, longer-lived, and they slow down and
  arc downward as they cool instead of shooting straight out.

## 0.30 — battle damage decals, repairs, smoke, fire and sparks
- **Damage decals**: hits now leave painted damage on the hull, lit with
  it: gun hits leave scorched pits, missiles and heavy shells blast holes
  with the frame showing through, ion beams melt gouges with heat-tinted
  edges, and a spot hit again and again becomes buckled, torn plating.
  Fresh hits glow for a few seconds. The old plain scorch marks are gone.
- **Repairs show**: as a ship gets health back (repair corvettes, docking,
  the Mothership), its marks are patched over oldest first with scrap
  plates in mismatched greys, welded and riveted, over the same spot. At
  full health every mark is patched. A new hit on a patch tears it open.
- **Smoke, fire and sparks** at the worst damage that hasn't been repaired:
  missile holes and heavy damage burn and smoke and spit bursts of hot
  sparks that cool from white to orange; beam gouges crackle with blue-white
  electrical arcs. They stop when the mark is patched. Up to 6 burning
  marks on big ships, fewer on small ones.
- **More marks**: up to 64 on the Mothership, carriers and destroyers, 32
  on frigates, 16 on corvettes, 8 on fighters (was 24 on everything). Each
  part of a ship only checks the marks near it, so it costs no more to draw.
- **Battle damage: On / Off** on the Display tab. Off hides the marks and
  effects; hits are still recorded, so turning it back on shows them all.
- The art is in the HD folder (damage_decals.png, damage_repaired.png,
  damage_glow.png) - paint over it to make your own; the README explains
  the layout. Saved games from 0.29 keep their marks.

## 0.29 — battle damage, groups, task bar, sound
- **Battle damage that lasts**: where shots and missiles hit a ship, the
  hull keeps a dark scorch mark, burnt along the line the shot came in on;
  fresh hits glow orange for a few seconds and nearby hits merge into
  bigger burns (up to 24 per ship). Repairs and docking still clear fire
  and smoke, but the marks stay through missions, hyperspace and saved
  games (each save gets a small .dmg file beside it). Shown with hull
  lighting Smooth, Shadows or Cel shaded.
- **Groups on the tablet**: Ships and Fleet tabs have group numbers 1-9
  showing how many ships each holds (dim when empty); tap one to select
  it, tap **Set** under it to make the current selection that group.
- **Task bar only from the tablet**: it no longer pops up when you look
  at the bottom of the view. Orders tab -> Open / Close task bar.
- **Shorter pointer**: the controller beam is 90 cm (or shorter, to what
  it's on); past that a faint thread runs on to the ship you're aiming at.
- **Bigger cutscene screen**: 5.5 m wide, up from 4.2 m.
- **Sound follows your head**: panning goes by where you're looking, and
  volume by how close you are to a ship in the scaled world, so zooming
  in makes a ship louder.
- **Cel shaded, small ships**: ink lines get thinner as ships get smaller
  on screen and stop below about 20 pixels, so distant fighters keep
  their colours instead of going black.

## 0.28.1 — Floating HUD switch removed
- The **Floating HUD** setting is gone from the Display tab. Setting it to
  Hidden also hid the tablet, so there was no way to switch it back. The
  HUD panel is now always shown; a saved "Hidden" is ignored.

## 0.28 — cel shading, illustrated textures, two settings tabs
- **Cel shaded** is a new Hull lighting choice (Display tab): light snaps
  into hard bands (with ship shadows in the darkest one), a cool rim of
  light runs just inside each ship's outline so it stands out against
  black space, and ink lines are drawn around hulls - a constant width at
  any zoom.
- **Illustrated textures**: a third Textures choice (Original / HD /
  Illustrated). The HD textures simplified into flat areas of colour with
  clean edges, made to go with Cel shaded but usable with any lighting.
  They live beside the HD ones (HD\il_00.pak ... il_04.pak, about 75 MB),
  and all three switch instantly.
- **Settings split into two tabs**: Comfort (turning, speeds, laser snap,
  haptics, main hand, button labels) and Display (view range, HUD, monitor,
  anti-aliasing, frame rate, glow, hull lighting, textures). Rows are
  roomier, with taller arrow buttons. Your saved settings carry over.

## 0.27 — HD textures
- **HD textures**: every ship, derelict, asteroid and trader texture
  (2,422 of them) has an upscaled copy at 4x the original resolution, made
  with the Real-ESRGAN "General v3" model at half denoise, which keeps the
  original weathering and markings. Team colours are applied to the HD
  copies exactly as to the originals. They live in the new HD folder
  (HD\hd_00.pak ... hd_17.pak, about 300 MB).
- New on the Settings tab: **Textures** - Original or HD (the default).
  Both sets stay loaded, so switching is instant: flip it while looking at
  a ship to compare. Without the HD folder the game simply uses the
  originals.
- Fixed a memory leak: every texture the 64-bit build loaded kept a second
  copy of its file in memory for the rest of the mission.

## 0.26 — smoother hull lighting and ship shadows
- **Smooth hull lighting**: ships are now lit per pixel in the headset
  instead of per corner, so light falls smoothly across curved hulls
  rather than in bands, and a soft highlight from the mission's main light
  slides across a hull as it turns. Faces the original artists made flat
  stay flat.
- **Ship shadows**: ships near your view cast shadows from the main light,
  onto each other and onto themselves - under a Mothership's overhangs, or
  across a frigate parked in its shade.
- New on the Settings tab: **Hull lighting** - Classic (the original),
  Smooth, or Shadows (the default: smooth lighting plus shadows). Shadows
  cost the graphics card the most; step down to Smooth if the frame-rate
  readout turns orange.

## 0.25 — sharper tablet, glowing weapons, bloom
- **Sharper tablet and button cards**: drawn at twice the resolution, so
  edges, buttons and text are cleaner in the headset. (The text is still
  the original game's font.) The Settings rows are a little tighter to fit
  the new setting.
- **Glowing weapon fire**: gunfire and tracers are drawn wider in the
  headset, sized for its resolution, with a soft glow around each bolt, so
  they no longer shrink to flickering hairlines.
- **Glow (bloom)**: new on the Settings tab - Off, Low (the default) or
  High. Engine glows, explosions, weapon fire and bright lights get a soft
  halo. The nebula backgrounds are left alone, and the sensor view, the
  pointers and your hands stay crisp. High costs the graphics card a little
  more; turn it down if the frame-rate readout turns orange.

## 0.24 — settings for comfort and left-handed players
- **Anti-aliasing** on the tablet's Settings tab: Off, 2x, 4x or 8x. It
  changes straight away, no restart. (The `/vrMSAA` launch option still
  sets the starting value the first time.)
- **Frame rate** on the Settings tab: Shown puts a small readout at the
  top left of your view - frames per second, milliseconds per frame and
  the headset's refresh rate. Its border turns orange when the game can't
  keep up with the headset.
- **Main hand: Left** swaps the hands: the pointing laser, its trigger,
  grip and stick (turn/zoom) move to the left controller, and the tablet,
  the follow laser and gliding move to the right. The face buttons
  (A/B/X/Y), the shoulder button and the d-pad stay where they are, since
  they only exist on one controller. The button cards follow along.
- The old command wheel's code is gone (it was already switched off in
  0.16); nothing you see changes.
- The package now includes the Homeworld source licence (LICENSE.txt) and
  a licenses folder for SDL2, the OpenXR loader, jsoncpp and FFmpeg. The
  README explains what the licence allows: personal, non-commercial use.

## 0.23 — solid holographic hands
- **New hands**: solid, see-through "holographic" hands in place of the
  wireframe box - palm, five jointed fingers, thumb and a short forearm,
  softly lit with glowing edges. The index finger curls as you pull the
  trigger and the other fingers close when you squeeze the grip, easing
  rather than snapping. Cyan normally, amber while the grip is held,
  violet while the guard (shoulder) button is held.

## 0.22 — end-of-mission hyperspace
- **Hyperspace to end the mission** is now on the tablet. When the mission
  lets you jump, a "Hyperspace ready" notice appears, the tablet turns to
  the Fleet tab and shows a "Hyperspace - mission complete" button; the
  Hyperspace button on the Orders tab lights up too. No ships need to be
  selected.
- Fixed: the Orders tab's Hyperspace button would have crashed the game if
  pressed (it had never been enabled in the campaign until now).

## 0.21 — B skips cutscenes
- **B skips** a cutscene or a between-mission movie (d-pad right still
  works too). A small "B  skip" hint shows in the corner of the cinema
  screen for the first few seconds.

## 0.20 — guard on the shoulder button
- **Guard moves to the right shoulder button** (Steam Frame). Hold it and a
  shield icon rides the tip of the laser - violet over a ship your
  selection can guard, grey otherwise. Let go on one of your ships and the
  selected ships guard it. Drag instead and a violet guard box opens, with a
  shield in its corner: the selection guards every one of your ships inside
  it.
- The right grip goes back to only adding to the selection.
- The game tries the likely names for the shoulder button and writes the
  one SteamVR accepts to homeworld-log.txt ("guard bound to ...").

## 0.19 — guard and special ability
- **Guard**: start a move with A, point at one of your own (or an allied)
  ships, hold the right grip - "Guard" shows on the HUD - and tap A. The
  selected ships guard it, and say so. Plain A still docks where it can.
- **Special ability on d-pad down**: the selected ships use their special
  ability (cloak, defense field, speed burst and so on - Homeworld's Z key).
  The HUD says how many ships used it, or that none can.
- Undo is no longer on the d-pad; it stays on the tablet's Orders tab.

## 0.18 — instant boxes, focus box, tablet fix
- **No waiting for boxes**: the select box (trigger), attack box (X) and
  the new focus box open the moment you hold the button and move the laser
  (a little over a degree). Press and release without moving is still a
  click.
- **Left-trigger focus box**: hold the left trigger and drag a yellow box;
  let go and the view follows everything inside it - your ships, enemies,
  asteroids, any mix - and the right stick orbits the group. A tap still
  follows the one thing the left laser is on.
- **Tablet no longer cut off**: the tablet and button cards are now drawn
  off-screen instead of in the desktop window, whose top could be lost
  when something on the desktop changed (seen after switching a
  controller on mid-game). Changes to the desktop window are now logged.

## 0.17 — cinema screen and mission movies
- **Cutscenes play on a big screen**: the in-game cutscenes (like the
  opening of mission 1) now show on a large flat screen in a dark room,
  about 4 m wide and 3.5 m away, instead of in 3D around you with the camera
  swinging about. The battle comes back when they end.
- **Movies between missions**: the animated movies before mission 1 and
  between missions now play (they never did in the VR build), on the same
  screen. Copy the game's Movies folder next to homeworld.exe (see the
  README). The build now includes four small FFmpeg DLLs to play them.
- Skip either with the game-menu button (d-pad right / Y).

## 0.16 — follow anything, right-grip adding, no wheel
- **Left trigger follows what the left laser points at** - your ships,
  allies, enemies, asteroids, dust clouds and derelicts, including things
  you can't select or order. The right stick then orbits and zooms around
  it; gliding lets go. From the sensor view it takes you down to it.
- **The command wheel is gone.** Everything on it is on the tablet or a
  button; Undo is now also a button on the Orders tab (for controllers
  without a d-pad).
- **Add to selection with the right grip** (was the left grip / left X):
  hold it while clicking a ship or drawing a box - pressing it any time
  before you let go counts. The box turns blue with a "+" while adding.
- **Sensor spheres no longer react to the laser**: they don't light up
  white, catch the laser or buzz; they only show what you can see. Ships
  inside can still be pointed at and boxed. Leaving the sensor view with
  nothing selected takes you back to where you were.

## 0.15.2 — tidy-up
- **Steady zoom on the sensor map**: how far you can zoom out is now
  measured from your fleet, so gliding to the edge of the map no longer
  lets you zoom out further than from the middle.
- **Smaller log file**: the detailed debugging lines are now off unless
  switched on (set HW_VR_DEBUG=1 before starting the game).
- Old code nothing used any more was removed (the original laser-sweep
  selection, the old point-and-jump, and four other unused functions).
  Nothing you see in game changes.

## 0.15.1 — gliding on the sensor map
- **The left stick now actually moves the sensor map.** The view was being
  pulled back to your fleet every moment, so gliding barely moved and
  snapped back (and the next zoom could jump). It now stays where you put it.
- **The glide stops at the edge** of the area your sensors cover, so you
  can't lose the map off into empty space.
- **No lurch** after closing the command wheel or a manager while the stick
  was pushed.

## 0.15 — from the second skirmish playtest
- **Right stick click follows your selection** and nothing else: the view
  locks onto the selected ships and the right stick orbits them. With
  nothing selected it does nothing, and it no longer jumps to whatever the
  laser is near. From the sensor view it also takes you back down to them.
- **Left stick click from the sensor view** takes you back to the normal
  view on your selection, and the green coverage spheres go with it.
- **Gentler gliding**: the left stick eases in and out, is softer near the
  centre, and is slower when pulled right back on the sensor map. The
  sensor view no longer re-centres on your selection as you zoom.
- **Sensor view**: the laser stops at the map instead of shooting off into
  the distance; asteroids and other resources show as amber dots; the green
  coverage is much fainter; ship icons are smaller with a dark edge so
  they read against the nebulae; your Mothership has its own ringed marker.
- **Pointer dot**: a small dot shows exactly where the laser meets the
  tablet or the command wheel.
- **Warships only**: holding left d-pad left no longer picks up the Carrier
  or Resource Collectors.

## 0.14 — from the first skirmish playtest
- **Orders tab on the tablet**: Build, Research, Launch and Hyperspace;
  the three tactics (the current one is lit); and the ship orders - Halt,
  Harvest, Dock, Special, Retire, Kamikaze and Scuttle (the last two ask
  for a second tap). Greyed when they don't apply. The command wheel stays
  as a shortcut. The Controls tab is now called Help.
- **Formations on the Ships tab**: Delta, Broad, X, Claw, Wall, Sphere,
  Custom, under the ship list; the current formation is lit.
- **Fleet tab**: a "Focus on the Mothership" button.
- **Ships answer when selected**, as they do to a mouse click.
- **Follow a ship**: right stick click on a ship locks the view onto it
  and follows it; the right stick then orbits it and zooms in on it. The
  laser only has to be near the ship. Gliding with the left stick lets go.
- **Much less buzzing**: no buzz as the laser crosses ships; new Settings
  option Haptics: Full / Reduced (default - no faint ticks, softer pulses)
  / Off.
- **Boxes open faster**: hold the trigger or X for a quarter second (was
  half a second).
- **Tablet stays solid** whenever it's anywhere near where you're looking;
  it only fades when it's far out at the edge of your view.

## 0.13.1 — tap A to move
- **A is now a toggle.** Tap A to start a move; the ghost follows your
  laser with A released, so you can aim, set the height with the right
  stick and draw a path with the trigger at your leisure. Tap A again to
  send them (on an object: go to it, dock, harvest or attack, as before).
  B cancels. Holding A and letting go still works the old way.

## 0.13 — button map, easier aiming, clearer views
From testing skirmish and the campaign in the simulator.
- **Button map on the controllers.** Turn a controller's face toward you
  and a small card beside it shows its buttons and what each one does
  (the Steam Frame layout, or your controller's). Settings → "Button
  labels": When looking (default), Always, or Off.
- **Aim help for X.** A tap of X attacks the enemy nearest where you point,
  within a wider area than selecting uses, so fast fighters are easier to
  hit. While X is held, the ship it will attack lights up.
- **"Orders unavailable" notice.** When the game won't take orders - a
  mission's opening narration, for example - pressing a button now buzzes
  both controllers and says why on the HUD, instead of seeming to do
  nothing.
- **Tablet fades when you're not using it.** It goes see-through so ships
  behind it show, and turns solid when your laser is on it or you look
  straight at it.
- **Sensor view opens on your forces.** It used to open showing the whole
  map, where your area could be a speck. It now opens around your own
  ships' coverage; zoom out (right stick) for the whole map.
- **Enemies stand out in the sensor view**: a filled red diamond with a
  dark edge, the same apparent size at any zoom. Cloaked enemies stay off
  the map unless a Proximity Sensor has found them.

## 0.12.2 — only see what your sensors see
- **Undetected enemies stay hidden.** The longer view range (6x by default)
  was drawing enemy ships far beyond what Homeworld ever showed - in a
  skirmish, the CPU's base 50 km away was visible from the first second.
  Now, past the original game's drawing distance, an enemy ship only
  appears when your sensors have found it: it is in the same area as one
  of your (or an ally's) ships or probes, or you have the Sensors Array
  and it isn't cloaked - the same rule as the sensor map. Hidden enemies
  get no marker or health bar and can't be aimed at, boxed or jumped to.
  Your own ships, allies and scenery keep the longer range.
- **Your sensor coverage in the sensor view.** Areas your ships and probes
  can see are shaded green with a green outline; clusters known only
  through the Sensors Array stay blue. Anything outside the green is
  unknown space.
- **Proximity Sensor range.** Each of your Proximity Sensors shows a
  cyan ring at its detection range, in both the normal and sensor views.
  (Probes see the area they're in, which the green shading shows.)

## 0.12.1 — seeing ships far away
From testing a skirmish against the CPU.
- **Distant ships get a marker.** A ring sized to the hull shrank to a pixel
  or two on ships tens of kilometres away, so the enemy was effectively
  invisible. Now any ship whose ring would be smaller than about a degree
  gets a fixed-size diamond instead: a filled **red** one for enemies,
  outlined green / yellow for your own and allied ships.
- **Easier to see on red backgrounds.** Every ring and marker has a dark
  edge, enemy marks are brighter and stronger than your own ships', so red
  still stands out against a red nebula.

## 0.12 — health bars, movement disc, groups, monitor view
- **Health bars** like Homeworld's over your selected ships, and over any
  ship your laser is on (green, yellow, red). They stay a readable size
  however near or far the ship is.
- **Movement disc**: while you hold A to move, Homeworld's faint disc is
  drawn on the movement plane around your ships, with range rings and
  spokes and a ring through the destination, so distance and direction
  read at a glance.
- **Groups on the left d-pad (Steam Frame)**: tap d-pad left to step
  through your saved groups (1, 2, 3 ... as Homeworld's number keys); hold
  it to select every warship in view (anything that can attack, except the
  Mothership). Add-to-selection stays on the left grip.
- **The monitor shows the headset view**: during battles the desktop window
  shows what your left eye sees with the interface on top, so people in the
  room can watch. Settings → "Monitor shows" switches back to the
  interface only.

## 0.11 — boxes, a tablet and settings
- **Attack box**: hold **X** (right controller) for half a second, then
  drag. A red box opens from where you were pointing; every enemy inside it
  lights up, and letting go sends your selected ships to attack them all.
  A quick tap of X attacks just the ship you point at. (On controllers
  without that button, B does the same when there is nothing to cancel.)
- **Select box**: hold the trigger on empty space for half a second, then
  drag a green box; letting go selects your ships inside it (hold the left
  grip or d-pad left to add to the selection). A quick pull on empty space
  clears the selection. This replaces the old "sweep the laser" selection.
- **One tablet in the left hand** with four tabs: **Ships** (the selected
  ships list), **Fleet** (fleet status and objectives), **Controls** (what
  every button does) and **Settings**. The backwards card on the right
  wrist is gone. The tablet flips to Ships when you select something and to
  Fleet when you clear the selection.
- **Settings** (remembered between games): smooth or 30-degree step
  turning, turn speed, glide speed, zoom speed, laser snap (how much the
  laser helps you hit small ships), view range and the floating HUD.
- **Faster**: the game no longer draws the whole battle a third time for
  the desktop window, which nobody sees while the headset is on. (The
  desktop window showed a black background in battle as a result, until
  0.12.)
- Old code for the removed table view, grabbing and wrist cards cleaned out.

## 0.10.2 — fixes from testing the first campaign mission
- Cutscenes no longer hang two black letterbox bars, or a black screen
  during fades, in front of you: the floating HUD stays see-through and only
  subtitles and text show on it.
- A move only snaps to an object when the laser is really on it (through
  its hull), not merely near it. Aiming a move past the Mothership kept
  catching the Mothership's huge targeting area and sending the wrong order.
- Tip: Y / d-pad right (Escape) skips a cutscene, as in Homeworld.

## 0.10.1 — friend or foe
- A faint ring around every ship in view, facing you: **green** for yours,
  **yellow** for allies, **red** for enemies. It brightens on the ship your
  laser is on. Hidden in the sensor view (which has its own colours) and
  never shown around a cloaked enemy.

## 0.10 — getting around and moving, Homeworld-style
From the second headset test. Design agreed in the navigation spec.
- **One view, like Homeworld's camera.** The table and bridge views are gone.
  The view looks at a focus point (a small marker in front of you at chest
  height), and zooming changes the battle's scale around it.
- **Glide** across the map with the left stick, in the direction you face.
- **Smooth turning** (right stick left/right) replaces the 30-degree steps.
- **Zoom** (right stick up/down). Keep zooming out and you pull back into
  the sensor view; keep zooming in on the sensor map and you dive back in.
- **Normal <-> sensor view on the right Y button** (Steam Frame), with a
  smooth pull-back / dive-in instead of a cut.
- **Jump**: point at a ship, an asteroid or a spot on the map and click the
  right stick; the view flies there. From the sensor view it also takes you
  back down to the normal view there.
- As in Homeworld, the view stays within about 15 km of your own ships;
  gliding stops at that edge instead of snapping back to the fleet.
- **Moving ships**: hold A and a ghost of your ships follows the laser
  across the movement plane, with a line from the ships to it. The right
  stick raises or lowers the destination (a drop-line shows the height).
  Let go to send them. Let go while pointing at an object and they go to
  it, dock, harvest or attack it instead.
- **Sticky aim**: the laser snaps onto ships up to about 2.5 degrees off, so
  small and distant ships are easier to pick.
- **Left grip** adds to the selection (on every controller).
- **Grabbing the battle is removed.** The "View mode" wedge is gone from the
  command wheel.
- **Fixed: the ship list was cut off** at the top (the game left a clipping
  area switched on; the list and the HUD now ignore it).
- The left-wrist controls card describes the new controls.

## 0.9.2 — table / bridge on a button
- Steam Frame: the right controller's **Y** button switches between the
  table and bridge views (it also stays on the command wheel). Other
  controllers have no spare right-hand button, so there it is on the wheel
  only.

## 0.9.1 — Steam Frame d-pad
- The game now uses the Steam Frame controllers' own layout when SteamVR
  offers it, instead of having them pretend to be Quest controllers. On the
  left controller's d-pad:
  - **up**: pause / resume;
  - **down**: undo;
  - **left** (hold): add to the selection;
  - **right**, or the View button: game menu.
- With pause on the d-pad, a left stick click goes back to focusing on the
  selection and bringing the battle back in front of you straight away (no
  need to hold it).
- On other controllers nothing changes: pause stays on a left stick tap.
- The log says which is in use: "VR: pause is on d-pad up".

## 0.9 — ship list, pause, turning the battle
- **Ship list in your left hand.** While ships are selected, a small panel
  is held above your left controller like a phone, listing the selection by
  ship type with a count and a health bar. Point at it with the right hand
  and pull the trigger:
  - a type's name keeps only that type selected;
  - **>** opens the type into its individual ships (each with a health
    bar; pull the trigger on one to select only that ship);
  - **+** adds every ship of that type in view; **-** removes the type or
    the ship;
  - along the bottom: Select all, Clear, Focus, and Group 1-9 (save the
    selection as a numbered group).
  The right stick scrolls a long list while you point at it. Drop your
  left hand and the list goes out of view; it takes the controls card's
  place while anything is selected.
- **Pause**: tap the left stick click to pause or resume. A "PAUSED" sign
  appears on the HUD, and you can still select ships and give orders while
  paused. Also on the command wheel (Pause / Resume).
- **Hold** the left stick click for half a second to focus on the selection
  and bring the battle back in front of you (that used to be a plain click).
- **Turn the battle 30 degrees** by flicking the left stick left or right
  (a quick 0.15 s turn; keep holding to keep turning). Left stick up/down
  raises and lowers the table. (The left stick used to orbit the game
  camera.)

## 0.8 — playing it in VR
From the first headset test: the controls were hard to use, the training's
Next button and the game menu couldn't be reached, and the battle didn't feel
like a place. Reworked, and tested against a simulated headset:
- **The battle sits on a table in front of you**, about waist height and an
  arm's length away, and stays level with the floor. A faint ring marks the
  table's edge. It used to float 14 metres away at eye level, tilted with the
  game camera.
- **Bridge view**: the battle a few metres out and several times bigger, to
  stand among the ships. Switch with "Bridge view" / "Table view" on the
  command wheel.
- **Grab the battle with the grips.** One hand drags it; both hands move,
  turn and resize it.
- **Floating HUD**: the game's interface (training text and its Next button,
  messages, the game menu, the task bar) is on a large see-through panel in
  front of you instead of on your left wrist. Only the interface itself
  catches the laser; you can point at ships through the rest. Build,
  Research and the other managers open on a large panel in front of you.
- **Simpler controls**:
  - Right trigger clicks: HUD buttons, wheel wedges, ships.
  - B is back/cancel only (holding B to attack is gone; point the trigger
    at an enemy, or hold A on it, to attack).
  - Y opens the game menu.
  - Tap the left trigger and the command wheel opens in front of you and
    stays open: point at a wedge and pull the right trigger. Holding the
    trigger and tilting the stick still works.
  - Hold left X to add to the selection (was the left grip).
  - Flick the right stick sideways to step through your ships (was grip +
    stick).
  - Undo moved to the command wheel.
- **Wireframe hands** at your controllers (the index finger curls with the
  trigger; the hand turns orange while gripping), and a ring on the floor
  under you.
- The game's mouse cursor no longer hangs in mid-air when you point at the
  battle.
- The log now names the controller layout SteamVR picked for each hand
  ("controller profile ..."). Added layouts for Vive wands, Windows Mixed
  Reality controllers and a generic fallback.
- The controls card on the left wrist describes the new scheme.
- While playing in the headset, the monitor shows only the interface (the
  battle is drawn for the headset alone).

## 0.7.4 — review fixes
From a full review of every change since Unbound 0.14, plus tests on 16:9 and
5:4 screens and a five-minute play session:
- Text on the monitor is crisp again when playing flat. The smoothed text
  added for VR panels in 0.5 was also applied without a headset; it now only
  applies when VR is running.
- The mouse stays on the picture's edge when moved over the black bars,
  instead of giving the game positions outside its screen.

## 0.7.3 — correct proportions on widescreen monitors
- The game is laid out for a 4:3 screen and was stretched to fill the
  window — about 1.8x too wide on a 21:9 ultrawide. On the monitor it now keeps
  its proportions, centred with black bars at the sides (or top and bottom on
  a taller screen).
- `/stretch` launch option restores the old stretch-to-fill behaviour.
- Mouse, clipping areas, the ship preview in the managers, ship selection and
  labels, cutscene letterboxing and screenshots all account for the bars. Some
  clipping areas were also wrong before whenever the screen resolution differed
  from 1024x768; they now scale correctly.
- VR is unchanged by this (the headset view never used the monitor's shape).

## 0.7.2 — save crash fix
- Fixed a crash a few seconds into the game: the training mission's first
  auto-save couldn't create the `SavedGames\Training` folder on Windows, and
  the error handling crashed the game. The folder-creation code split paths on
  backslashes, but the path had already been rebuilt with forward slashes, so
  it tried to create several missing folders in one step, which Windows
  refuses. Saves now create every missing folder level.
- A save that still can't be written no longer crashes the game; it is logged
  and the game reports the failed save instead.
- Folder creation on Windows uses native Windows calls and logs the Windows
  error code if it fails.

## 0.7.1 — diagnostics
- Everything the game reports is written to `homeworld-log.txt` next to the
  .exe (previously lost on Windows), including all "VR:" lines.
- On a crash, `crash-report.txt` records exactly where in the code it
  happened, so crashes can be traced and fixed.
- Hidden `/crashTest` launch option deliberately crashes at start-up, to check
  the crash report works.
- No gameplay changes.

## 0.7 — anti-aliasing, version numbers
- 4x multisample anti-aliasing on the 3D world at full headset resolution.
  `/vrMSAA <n>` changes it (2, 4, 8; 0 turns it off). Falls back to no
  anti-aliasing if the graphics card refuses it.
- Version numbers in the window title, the main-menu version line and the log.
- This changelog.

## 0.6 — full headset resolution
- Each eye renders at the resolution SteamVR asks for, instead of being capped
  at the monitor's resolution. SteamVR's resolution setting now controls it.
- Falls back to the old window-sized method if the graphics driver refuses the
  per-eye buffers. The log says which method is in use.

## 0.5 — visual polish
- Texture filtering raised to the graphics card's maximum (16x anisotropic,
  from 8x): sharper hull textures at glancing angles.
- Smooth-edged text on panels and wrist cards, instead of blocky pixels.
- Stars sized for the headset's pixel density so they don't shimmer.

## 0.4 — distant objects
- Asteroids, dust and gas clouds, nebulae, missiles and effects now stay
  visible out to the same view distance as ships, and fade out instead of
  blinking out at the original game's range.

## 0.3 — view distance
- Ships drawn 6x the original game's distance by default (the Quest build uses 3x).
- "Range" wedge on the command wheel's View page cycles 3x / 6x / 10x.
- `/viewDistance <n>` launch option (1–10).

## 0.2 — quality-of-life fixes
- Saving over an existing save asks before overwriting (it didn't on desktop).
- Running out of the game's memory pool is logged instead of crashing silently.
- Fixed a sound race on restart that could cause rare crashes, which was
  completely unguarded on Windows.
- Player name defaults to the Windows account name.

## 0.1 — first Windows PC VR build
- Windows desktop build fixed (it no longer compiled).
- VR layer ported from Quest/Android (OpenGL ES, EGL) to Windows (desktop
  OpenGL, WGL) through OpenXR, for SteamVR.
- Valve Index controller bindings added alongside Quest Touch.

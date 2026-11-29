# Changelog

## 2.5.0

**The continuous warp no longer distorts scenery around moving objects**: the scenery beside the weapon, a character
or anything nearer moves where its own motion takes it, and the gap left behind is filled steadily from what is
behind. The HUD now holds with HDR and the game's frame generation together, DLSS works in DirectX 11 games,
controller turns are evenly paced, and FrameWarp comes back at once after a video-memory pause when reprojection is
turned off and on. As with every update, the settings remembered per game go back to the defaults (*Record detailed
diagnostics*, the panel's size and the frame counter's size stay).

### Continuous warp

* **No more stretched scenery beside the weapon, characters or anything nearer.** The warp still decides what holds
  still and what moves, but the scenery it dragged along beside a nearer thing is now shown where its own motion takes
  it. The gap that leaves is filled from the background memory where it has the spot, else from the far surface's own
  edge, kept steady across game frames (up to three) so it does not wobble.
* A nearer thing's 1-pixel anti-aliased outline stays with it only where it moves differently from what is beside it:
  the far ground at the horizon no longer drags specks of sky below the line.
* **Strafing: no dark line beside a near object's edge.** Where a strafe uncovers what is behind a pillar or wall, the
  strip was filled from the near object's own edge; it now takes the farther surface.
* XPAR Frame Generation blends in the frame before only near what moves on its own; scenery whose motion vectors differ
  a little from the camera's is no longer mixed with the frame before.

### HDR and the game's frame generation

* **Cyberpunk 2077 with DLSS Frame Generation and HDR together: the HUD no longer warps with the picture.** With HDR on
  the game hands Streamline its HUD-less picture in R11G11B10_FLOAT, which FrameWarp refused: no HUD layer, the HUD
  found by detection and moved with the scenery (frame generation alone or HDR alone were fine). The format is now
  taken. It holds the frame's own HDR10 values, only rounded coarser, and differences within that rounding count as
  none, so the HUD layer taken from the pair is the HUD alone.
* **Resident Evil Requiem with DLSS Frame Generation in HDR: the menu and HUD are no longer far too bright.** The game
  tags its UI layer in SDR values while it draws the UI at a lower HDR10 level; FrameWarp laid it as stored. An 8-bit UI
  layer on an HDR picture with a HUD-less picture beside it is now left out, and the HUD taken from the HUD-less picture
  and the frame instead, in the frame's own encoding.
* **Cyberpunk 2077: after turning frame generation (and HDR) off in game, the HUD no longer moves with the picture
  until a restart.** Once frame generation has been on in a session, the game draws its final picture into an
  intermediate texture and copies that onto the screen, and keeps doing so after frame generation is off. FrameWarp's
  HUD-layer pattern did not see the end of such a frame; a final picture drawn whole while the HUD layer was drawn now
  ends the frame too.

### New

* **DLSS in DirectX 11 games gives FrameWarp the game's depth and motion vectors.** FrameWarp took DLSS's inputs only
  in DirectX 12 and Vulkan games; a DirectX 11 game calling DLSS directly fell back to ReShade's depth and FrameWarp's
  own motion estimate. DLSS's DirectX 11 calls are now taken as well (Baldur's Gate 3). Streamline's tagged depth and
  motion vectors are read in DirectX 11 games too (no such game tested yet).
* **The game's own HUD layer in DirectX 11 games.** A game that clears a screen-sized texture to transparent, draws its
  HUD into it and has its final draw read it (Baldur's Gate 3) now hands that layer over as the HUD: the whole HUD,
  exactly, as in DirectX 12 and Vulkan games.
* **Even pacing (controller)**, on by default. With the right stick turning the camera, the turn shown between game
  frames followed when each frame arrived, and a game's frames can carry uneven game time while arriving evenly (Earth
  Defense Force 6 simulates in 60 Hz ticks: at ~47 fps a held stick's turn ran at two speeds in turn). The turn shown
  now follows the stick, fitted to the game's own camera over its last frames, and is used only where the fit explains
  the turn; the mouse is shown as before. Shown with `ShowAllSettings=1`.
* **Whole pixels (XPAR engine)**, on by default. The warped picture takes the nearest of the game's own pixels instead
  of blending neighbours: a blend softened fine detail by how far between pixels the warp landed, so an object went
  sharp and soft at random while turning (Dark Souls Remastered). Shown with `ShowAllSettings=1`.
* **Take the HUD from** in the panel: Automatic (as before), the game's own HUD layer only, the learned HUD point only,
  or always detected, for a game where the wrong one is taken.
* **Video memory: turning reprojection off and on tries again at once.** While FrameWarp holds something back for lack
  of video memory (the sight reticle layers, the background memory, or FrameWarp itself paused), turning *Enable
  reprojection* off and on brings everything back at once and checks again; with still no room it goes straight back
  to where it was. It still comes back by itself once there is room. `VramRetryOnToggle=0` under `[FrameWarp]` turns
  this off.
* **Auto latency's choices are named by what they trade**: **Balanced mode (clean edges, default)** (was "Lowest
  latency without edge fill"), **Newest camera input possible (worse artifacts)** (was "Camera as of now
  (edge-limited)"), whose **No edge limit** is now on by default, and **No latency added or removed by XPAR** (was "XPAR
  adds no latency"). The saved values stay the same.
* *Relearn* also shows with HUD learning off while a learned point is saved.

### Fixes

* **Games whose overlays make swap chains of their own get reprojection again.** FrameWarp followed the newest swap
  chain made in the game; the Epic Online Services overlay makes a hidden 2x2 one right after the game's (Earth Defense
  Force 6). A swap chain made later now takes over only once it presents.
* **Streamline games that hand over no camera get reprojection**: the camera is worked out from the motion vectors.
* **HUD learning works with a multisampled back buffer** (Earth Defense Force 6, 8x MSAA).
* **A learned HUD point is kept for the next launch**; only *Relearn* deletes it. A point dropped for a moment is set
  aside for that run only.
* **HUD detection learns where the HUD is large and the scenery dark** (Baldur's Gate 3, DOOM Eternal's dark scenes).
* **HUD learning picks, keeps and drops its point more reliably**: a point is picked only once it holds most of the
  HUD the detection has confirmed, and a title screen, a loading screen, a hidden HUD or a still camera no longer drop it.
* **Relearn forgets everything learned about the game's HUD**, as on a fresh start.
* **No shakes after the ReShade menu was open**, and the learned HUD point is no longer dropped by it: nothing is
  learned from frames with the menu drawn on them.
* **Motion vectors**: found in DirectX 11 games that clear them before presenting (Earth Defense Force 6); the search
  tries every candidate again after 3 minutes; a candidate is refused as a frame late only when it reads late twice in
  a row.
* **Camera model**: it learns cameras with no smoothing; games that read the mouse well before they set up the frame
  (DOOM Eternal: the camera followed 7-16% closer in yaw and 25-34% in pitch); and Windows 11's merged mouse messages,
  each spread over the time since the one before (up to 10% closer).
* **The manual latency slider shows with Auto latency set to Off.**
* **A HUD made from a HUD-less picture keeps the frame before's coverage**, not the one two frames back.
* **Rare timing and resource faults found by two outside code reviews**: a frame shown with another frame's camera for
  one frame; GPU bindings rewritten while a warp could still read them; the warp's second pass over GPU limits at 4K;
  textures that could not be made used anyway; objects left on the old device when a game recreates it.

### Performance

* **FrameWarp interrupts the game less often**: a refresh with nothing new to show sends nothing to the GPU, and a game
  frame's work goes as two pieces instead of three (+1-2 fps in game).
* **The continuous warp's field is solved only where something is torn** (35-50% less GPU time for the solve), and the
  blend's halo passes, the no-warp mask and the sight-window search work only where they can change the picture.
* **A sight-reticle layer no longer sends every refresh to the full warp.**
* **FrameWarp's own motion estimate** (games without usable motion vectors): its costliest pass 3-4x faster, the same
  result.

## 2.4.0

**XPAR Frame Generation**: characters, weapons and everything else that moves on its own are now shown where they are
at every refresh, not only the camera. The game's ReShade effects show on FrameWarp's picture on every path, the
game's own frame generation works better (old Streamline included), walking backwards no longer breaks the floor
or the gun apart, and the frame counter can show the game's frame time and the frame rate with frame generation.
As with every update, the settings remembered per game go back to the defaults (*Record detailed diagnostics*, the
panel's size and the frame counter's size stay).

### XPAR Frame Generation

* **New, on by default: moving things shown between the game's frames.** Until now only the camera, the
  first-person weapon and the hands were shown at every refresh where they were at that moment; a character or
  anything else moving on its own stayed where the game's last frame had it and stepped at the game's frame rate.
  Now every refresh is drawn from the game's last two frames, blended along each moving thing's own motion, and what
  a mover uncovers is taken from the frame before. Weapon animations, reloads and walking characters move at the
  display's rate, without the small distortions the warp alone left on them.
* Only the motion the camera does not explain is blended: things that move with the camera stay sharp, and a sight's
  glass drawn without depth (Metro 2033 Redux) no longer leaves a copy beside the gun.
* No black cracks beside the weapon or frayed outlines on movers in fast turns.
* Needs the game's motion vectors (any game with DLSS or FSR, and games whose vectors FrameWarp finds) and the XPAR
  warp engine. It does nothing while the game's own frame generation runs, whose images already show moving things:
  the option is greyed out in the panel then. With a still camera, refreshes are drawn only where the game gives
  motion vectors.
* *XPAR Frame Generation* in the panel (Warp), `ObjectInterpolation=0` under `[FrameWarp]` turns it off.

### Walking backwards and near the lens

* **Walking backwards, the floor no longer breaks into specks** (DOOM Eternal): a few pixels of the hands right at
  the screen's foot were taken for scenery a hand's breadth away and dragged the floor hundreds of pixels along.
* **The first-person gun no longer shreds walking backwards** (DOOM Eternal): parts of it that were never drawn in the
  frame before were moved by thousands of pixels.
* **Single points right in front of the camera no longer tear the whole picture** (Returnal's grass).
* **No more dark specks flying off a near object's outline while the camera turns** (Armored Core VI): specks per
  frame 55 to 6 in a recorded turn, at no measurable cost.
* **The camera no longer jumps a whole frame ahead when a game frame never reaches FrameWarp** (DOOM Eternal at 60 fps).

### Weapons

* **A spent casing no longer bends the scenery around it when firing** (Cyberpunk 2077): the game gives a casing a
  motion vector back to the ejection port; such vectors are now checked against the frame before.
* **A weapon or hand coming into the picture no longer makes it burst for a frame** (a weapon swap, the end of a
  reload): a part still on its way in appears where the game drew it, whole.

### The game's frame generation

* **The weapon and hands are no longer smeared or pushed aside** on the generated images (Cyberpunk 2077, DLSS FG):
  the scenery beside the weapon took the weapon's depth and was thrown aside, and while strafing the weapon was
  pushed 10-22 px and the distance wobbled. Without frame generation nothing changes.
* **DLSS Frame Generation with an old Streamline is taken** (Returnal): FrameWarp stood aside for good once frame
  generation started.
* The search for the game's camera also runs while the game's frame generation does (Returnal).

### ReShade effects

* **The game's ReShade effects are drawn on FrameWarp's picture, on every path** (GitHub issue 21, S.T.A.L.K.E.R. 2).
  When FrameWarp took the game's picture without its HUD, or frame generation's images, the preset was missing.
  FrameWarp now draws the game's preset on its own picture every refresh with the game's own ReShade, and switches
  the game's effects off meanwhile, so they are never drawn twice. Edits in the ReShade menu carry over within a
  fraction of a second; while the menu is open the game draws its effects as usual. The HUD is graded as with
  ReShade alone. Cost: the preset's GPU time once a refresh instead of once a game frame (shown in the panel).
  Depth-based effects get no depth on FrameWarp's picture. *ReShade effects on XPAR's picture* in the panel, on by
  default; it takes effect when the presenter starts.
* FrameWarp's own effect is now `XPAR.addonfx` (was `XPAR.fx`; the installer replaces it).

### HUD

* **HUD learning holds Metro 2033 Redux's whole HUD**, not only its ammo digits: the panel, the magazine and bullet
  icons and the subtitles stay put. Other games are unchanged.
* **HUD learning settles in games that copy their finished picture onto the screen** (Returnal): it used to try the
  same few places round and round for the whole session.
* A learned HUD point no longer lets the HUD warp when the game's frame generation is switched on.
* HUD learning pauses while the game's frame generation runs, and takes no copies while the game shows no frames
  (title screens, menus, loading): Armored Core VI's launch 7363 copies to 61, about 2.8 s of GPU time saved.

### Frame counter and panel

* **The frame counter can show more**:
  - *Latency under the frame counter* (off by default) adds **FT**, the game's frame time in ms, and **XPAR**, what
    FrameWarp adds (+) or takes off (-) against the game's own latency.
  - While the game's own frame generation runs, **WITH FG:** under GAME shows the frames a second with it, generated
    images included.
* **Panel size** draws the XPAR panel 1x to 4x bigger, and the frame counter has its own size, 1x to 4x. Both are
  kept over updates.
* The XPAR panel opens as a tab in ReShade's bar, and stays a loose window if you pull it out.

### Performance and stability

* **Fixed: the presenter could freeze for good when it started in a heavy scene** (DOOM Eternal, Metro 2033 Redux):
  a deadlock between its GPU queues and Windows' compositor.
* The sight-reticle check costs less per game frame (Metro 2033 Redux at 4K: 0.66-0.75 to 0.25-0.46 ms), the warp's
  plain-pixel pass 11-16% less, the learned HUD detection about 10% less; XPAR Frame Generation's passes were rewritten
  to cost a fraction of their first version.

### Diagnostics

* The add-on's GPU line in `ReShade.log` is per real present, so a launch no longer reads far too high.
* Sequence recordings (Ctrl+Shift+F8) keep the game's generated images.

## 2.3.0

The character and the weapon are no longer cut out and held still: a continuous warp moves every pixel and leaves no
gaps to fill. Games with standard (not reversed) depth now work, the warp costs less on every refresh, a hang caused
by the Steam overlay is gone, and FrameWarp shows its own small frame counter.
As with every update, the settings remembered per game go back to the defaults (*Record detailed diagnostics*
stays).

### The continuous warp replaces the holding mask

* **Nothing is held but the HUD.** Until now the character and the weapon were cut out of the picture, held where the
  game drew them, and the scenery that the turn uncovered beside them was filled in from memory or from the pixels
  around. Their outlines left copies and seams behind. Now every pixel gets its own displacement, and no two
  neighbouring pixels may pull apart by more than half a pixel per pixel: the nearer one keeps its motion, the scenery
  beside it stretches a little instead of tearing. There are no gaps by construction, so nothing is filled in and no
  outline is copied. Cyberpunk 2077 and Resident Evil Requiem looked much cleaner around the character.
* A sight's glass now moves with the camera through the warp instead of being held.
* The field is solved on blocks sized to about 480x270 of them at any render resolution, so the result is the same at
  every resolution. Cost in game: 0.22-0.50 ms of GPU time per refresh at 4K.
* Known: in very fast turns (200-250 px between frames, Armored Core VI) the scenery right beside a large character
  can be dragged along with it.
* `ContinuousWarp=0` under `[FrameWarp]` in the game's `ReShade.ini` holds the character and weapon the old way.

### Games with standard depth

* **Games whose depth is not reversed now work properly** (checked on Metro 2033 Redux). The motion analysis and the
  follow share read the depth as if it were always reversed, so in these games nothing was ever found attached to the
  camera: the first-person gun was warped as scenery a metre away and thrown up to ~450 px across a 4K screen as the
  camera moved between frames. Games with reversed depth are unchanged.
* A held weapon that swayed between game frames sent all its pixels through the warp's slowest path (Metro 2033
  Redux: 4.2-4.5 ms a refresh, refreshes fell to 100-110 a second at 120 Hz). It now takes the cheap path.

### HUD

* **HUD learning works on DirectX 11 games whose back buffer can only be displayed** (Metro 2033 Redux): the picture
  is compared through a copy. Before, no candidate was ever scored. Metro's HUD is now learned and kept, at 0.05 ms a
  game frame.
* While the game hands its HUD over itself, HUD learning is paused and its hooks no longer run on every draw of the
  game's render thread. The panel says "paused - the game gives its HUD itself" instead of "trying 00000000".
* The check of the upscaler-output HUD against the camera's motion costs about half as much (Metro 2033 Redux at 4K:
  5.6-6.3 ms a game frame down to 2.95-3.31 ms).
* Sight reticle layers are used only while a sight's window is actually seen, and made again from nothing after a gap
  (a stale patch could stay at the screen's centre).

### Steam overlay hang and frame counter

* **Fixed: the presenter could freeze a few seconds into a session and stay frozen after the game closed.** The Steam
  overlay followed the game into the presenter's process, hooked its present, and in some sessions waited there for
  good (Armored Core VI, twice in a row). The presenter is now started by Windows Explorer instead of by the game, so
  the overlay is not loaded into it. If Explorer does not start it within 10 seconds, or the game runs as
  administrator, it is started the old way.
* A watchdog ends the presenter if a present ever blocks for over 2 seconds, or if it does not shut down within 5
  seconds of the game closing: the game then goes on without reprojection instead of under a frozen picture.
* **New: a small frame counter**, on by default in the top-right corner: GAME, the game's frames a second, and OUT,
  the refreshes shown a second, in small grey text with no background. FrameWarp's picture covers the game's window,
  so counters drawn into the game, the Steam overlay's among them, stay under it. *Frame counter* in the panel picks
  the corner or turns it off (remembered per game). It is drawn only over its own few pixels: nothing is added to the
  rest of the picture.

### Performance

* **The default warp costs less per refresh**: the plain pixels go through a small, fast pass and only the rare ones
  through the full warp. Armored Core VI at 4K: 1.00-1.11 ms down to 0.59-0.82 ms a refresh.
* The game frame's work is scheduled between the refreshes instead of competing with them (Metro 2033 Redux: a refresh
  went from about 6 ms to 3.5-4.5 ms while turning). `IntakeBetweenWarps=0` turns it off.
* When the GPU is the limit, the game is held to one frame queued: fresher frames, less latency. `QueueLimit=0`
  turns it off.
* Lossless passes over the default path: about 0.2 ms less GPU time per game frame and per refresh, and the add-on's
  motion search stops its per-bind bookkeeping once the game's vectors are found.
* The upscaler-output HUD detection's final pass works on 2x2 pixels per thread.

### Defaults and panel

* **Forward splat is off by default**: every pixel is found by the search through the continuous warp.
  `ForwardSplatWarp=1` turns it back on.
* The background memory is kept at a quarter of the picture's resolution by default (no difference seen, less video
  memory).
* Settings the current warp path does not use are greyed, with the reason in their tooltip.
* Nothing is logged, written or measured for logs unless *Record detailed diagnostics* is on. Crashes are still
  logged.

### Camera search

* DirectX 11 games that fill their constant buffers in place without binding them again (Metro 2033 Redux) are now
  searched too.

### Installer

* "Update all" (menu option A, `-UpdateAll`): updates every older FrameWarp install it finds in the Steam libraries
  and in its own list, leaves same or newer versions alone, and skips a game that is running. `-SteamPath` points it
  at a Steam folder.

## 2.2.0

FrameWarp now finds the game's own camera and motion vectors by itself: in games without DLSS or FSR, and in games
whose DLSS or FSR is handed no camera. The picture then moves with the game's exact camera instead of one worked out
from the picture or from motion vectors. Vulkan games now run without DLSS too, the depth is handed over at the game's
own render size, and the panel shows only the settings worth touching. The measured orbit pivot is gone: turns are
predicted on the spot in every game.
As with every update, the settings remembered per game go back to the defaults (*Record detailed diagnostics*
stays).

### The game's own camera, found

* **Camera search.** In games that hand FrameWarp no camera, the add-on reads the constant buffers the game fills
  and keeps every matrix shaped like a camera, together with where it lies. The presenter checks each one against the
  motion the frames show: a camera predicts the motion at every point from depth alone, with nothing to fit, and a
  light's, a bone's or an object's matrix does not. The one that fits is followed: the turn, the movement and the
  field of view are taken straight from it instead of being estimated. Nothing is set per game. It works on DirectX 12,
  DirectX 11 and Vulkan (on Vulkan through the memory the game keeps mapped).
* Measured on frames that move: Resident Evil Requiem 93-100%, Dark Souls Remastered 273-300 of 300, Enshrouded
  287-300 of 300, DOOM Eternal 212-295 of 300, and Armored Core VI, Cyberpunk 2077 and Resident Evil 2 on most of
  them. Armored Core VI went from 47-49 to 50-51 fps, because estimating the camera from the picture was no longer
  needed.
* **Also in games with DLSS or FSR but no camera** (DLSS or FSR called directly, without Streamline: DOOM Eternal,
  Enshrouded and others): the camera found replaces the one estimated from the upscaler's motion vectors. While the
  game hands its camera over itself (Streamline), the search is paused.
* Some games bind the next frame's camera before a frame is shown (DOOM Eternal). On every frame, this frame's values
  and the frame before's are both tried, and the one that fits the motion is used.
* The temporal anti-aliasing jitter is taken out of the camera (standing still in Cyberpunk 2077 made the picture
  shake with it).
* The places that hold the camera are remembered and read every frame. Whole frames are searched only when the camera
  stops agreeing with the motion on a frame that moves. Cost: about 5-6 ms of CPU time per frame across the game's
  threads while a whole frame is searched in Cyberpunk 2077, and much less once the places are held. In a GPU-bound
  game no frame rate was lost (Cyberpunk 2077: 70 fps with the search on and off).
* The panel says where the camera comes from: handed over by the game, found (and on how many frames), or estimated.
* Switching DLSS off mid-session no longer leaves the camera estimated for good (DOOM Eternal): what the search learned
  from one source is dropped when the source changes.
* `CameraSearch=0` and `CameraUse=0` under `[FrameWarp]` in the game's `ReShade.ini` turn it off.

### The game's own motion vectors, found

* **Motion search** (DirectX 12 and DirectX 11, games without DLSS or FSR): every large render target the game draws
  is tried, and each channel is fitted against the motion the pictures show, over turns both ways and across frames.
  Nothing is assumed about format, channels or units. The game's own motion vectors replace the motion worked out from
  the picture: exact, and cheaper. With XeSS (or no upscaler), Cyberpunk 2077's depth and motion now cost the
  presenter what they cost with DLSS (0.11 ms per game frame, from 0.8-1.3 ms).
* **Games that draw motion vectors only on what moves by itself** (characters, grass), and leave the rest at the
  value the target was cleared to: Dark Souls Remastered clears 91.5% of its picture. Those are found too. The game's
  vectors are used where it drew them. Elsewhere, the scenery's motion comes from depth and the game's camera when it
  was found (as the game's own anti-aliasing does), and from the picture otherwise.
* A target whose vectors show the frame before's motion is refused.
* Vulkan games are not searched: Enshrouded's target held the frame before's motion on most frames and the scenery
  juddered. They use the motion worked out from the picture, with the game's camera when it is found.
* `MotionSearch=0` under `[FrameWarp]` turns it off.

### Games without DLSS or FSR

* **Vulkan games run without DLSS too**: Enshrouded with its built-in FSR 3 or no upscaler, and DOOM Eternal with DLSS
  off. The depth goes through the Vulkan transport.
* **The depth is handed over at the size of the game's own depth buffer**, at most half the picture above 1440p.
  Cyberpunk 2077 with XeSS gets 1280x720 instead of 1920x1080: less to process, and the game's own pixels.
* The ReShade feed starts once the game draws a 3D scene, not in the menus at the start of a session. Started there,
  in a game whose upscaler comes with gameplay, it took video memory before the game loaded its world: Enshrouded on
  an 8 GB card ran at 6-8 fps for a minute after loading. The depth buffer is chosen again once the scene is shown,
  and the panel says while the feed waits.
* **Depth choice fixes:**
  * A depth buffer checked during a fade-in from black is checked again later, instead of losing to the wrong
    buffer. Enshrouded chose a 640x360 copy that way for a whole session.
  * A reduced copy of the depth no longer beats the depth it was reduced from.
  * Games that draw into two depth buffers in turn have both read, and the one drawn each frame is used. Enshrouded's
    picture shook because every other frame's depth was the frame before's.
  * A smaller buffer of the same shape coming into use makes FrameWarp choose again. Opening a menu in Cyberpunk 2077
    with XeSS no longer moves the feed to the 4K buffer.
* Each picture stays with its own depth and motion. The estimated camera keeps a model while it explains the frames
  better, and the field of view is learned from turns and movement together.

### Character and weapon

* **The measured orbit pivot is gone**, and the *Orbit pivot* option with it: turns are predicted on the spot in
  every game. A wrong pivot changed the camera's distance and made the character judder in turns. With the character
  moved by its own share of the turn, every tested game looked cleaner without the pivot.
* The camera model no longer learns from a grab or a cutscene, a half-second that turns far faster than your mouse
  does. The controller stick's response curve is now chosen correctly for pitch too.

### HUD

* **Faint HUD strokes that give off their own light are held**: Cyberpunk 2077's shotgun crosshair (thin brackets)
  no longer slides with the scenery. Dark see-through backdrops still move with it.
* Whether a colour HUD layer is used is decided by most frames over the session. A menu or a screen effect no longer
  turns it off for seconds (Armored Core VI's crosshair slid and snapped back).
* HUD detection leaves out characters that move by themselves: a third-person character stays put on screen as the
  camera turns round it, as a HUD does. Resident Evil 2 showed speckles of HUD over Claire.
* A HUD layer the game stops drawing is taken as a hidden HUD, not as a frame to learn from.

### Panel

* **Only the settings worth touching are shown**: Auto latency, Prevent GPU queueing, Uncovered screen edges, Force a
  borderless window, the controller and the debug switches. The others keep working at their defaults (or at what
  `ReShade.ini` remembers); `ShowAllSettings=1` under `[FrameWarp]` shows them all.
* Removed: *Orbit pivot* (with its distance), *Camera turns only* and *XPAR frame generation*.

### Performance and video memory

* The warp's checks of what is held near each pixel run once per shown game frame instead of on every refresh. At 4K
  a refresh between game frames went from 1.82 to 1.17 ms in Armored Core VI, with the output identical byte for
  byte.
* The presenter's shaders are compiled when it is built, so a game's first start compiles nothing.
* The scenery taken out from under a colour HUD layer is kept in the picture's own format: 32 MB less at 4K (twice,
  with the frame shown).
* Sight reticle layers are made only for a sight near the screen's centre. Armored Core VI, which has no sights, no
  longer allocates 128 MB at 4K for them.
* The camera search's hooks are paused while the game's upscaler hands its camera over.

## 2.1.0

The HUD now keeps its faint parts: thin lines, glows and see-through plates stay put while the scenery under them
moves. Characters and guns hold together better while turning, DOOM Eternal runs again, Enshrouded uses its motion
vectors, and the warp uses less video memory and GPU time. Three more games tested: Armored Core VI, Enshrouded and
The Blood of Dawnwalker.
As with every update, the settings remembered per game go back to the defaults (*Record detailed diagnostics*
stays).

### HUD

* **HUD layers with their colour.** The add-on now hands the game's HUD layer over with its colour, not only how
  much it covers. FrameWarp takes the HUD back out of the picture, moves the scenery under it and lays the HUD over
  it again. Armored Core VI's ring and crosshair, DOOM Eternal's glow around the objective and Resident Evil
  Requiem's ring HUD no longer slide with the scenery. How each game blends its HUD is measured from the picture
  itself, and the colour is used only where the game's picture matches the layer exactly (Cyberpunk 2077 draws its
  HUD brighter than its layer: there the layer's coverage is used, as before).
* **HUD from a HUD-less picture.** Games that hand over a HUD-less picture without a HUD layer (The Blood of
  Dawnwalker): the HUD is taken from the two pictures as a layer, instead of every pixel that differs being held. A
  faint backdrop behind text no longer leaves boiling speckles over the scenery.
* Faint HUD panels are seen through in games without motion vectors too.

### Character and weapon

* **No cracks across characters while turning** (Resident Evil 2's Claire, her hair and hands). What is held in a
  sight is now only what is on its glass.
* **Cyberpunk 2077's gun stays whole when leaving aim while walking.** A change of field of view (aiming) no longer
  teaches the warp that the gun stopped following the camera.
* **No bright copy of a character's edge** sliding opposite the turn in the scenery the turn uncovers beside it.
* Resident Evil Requiem's lines across Leon are gone; the character/weapon's share of your turn is counted from the
  frame on screen (no small jolt once per game frame).

### Camera

* **Orbit pivot is Off by default.** The measured pivot wandered whenever the camera did more than circle the
  character; set it to *Measured* for games that circle a character and give DLSS or FSR no camera.
* **Wait for the camera model** is gone from the panel (off).
* **New option: Camera turns only** (off by default, remembered per game): only the camera's turns are reprojected;
  walking and strafing come from the game's own frames.
* Scenery is measured against the camera's whole motion while it moves.

### Background memory and screen edges

* **New option: Background memory resolution** - Full, 1/2 (default) or 1/4. It no longer drifts while carried with
  the camera, and the edge of what it remembers no longer darkens (the black lines along the screen's edges
  walking backwards in Cyberpunk 2077).
* **Uncovered screen edges: Dithered** (new default) shows the game's frame as it is there, mixed into the warped
  picture in a fine pattern near the edge - noisy, not smeared.

### Games

* **DOOM Eternal runs again.** It quit at its menu: its uncapped splash and menu ran at 1100-1700 frames a second.
  While a game runs faster than twice the monitor's refresh rate by itself (menus, splash and loading screens), it
  is held to that; play is never touched.
* **Enshrouded's motion vectors are used.** Its DLSS motion vectors (Vulkan, R16G16_SNORM) were turned away and
  FrameWarp worked the motion out from the picture instead.
* **Armored Core VI**: its HUD layer (cleared to opaque black, alpha inverted) is found.

### Performance and video memory

* The warp reads the HUD layer only where it has something (about 10% less GPU time per refresh in Enshrouded).
* About 90 MB less video memory at 4K: a layer made from a HUD-less picture is kept in 8 bits when the picture is
  (HDR stays in half floats), and the background memory's depth in one channel.
* Direct3D 12: the HUD layer is written straight into what the presenter reads - one full-screen copy less per game
  frame.
* The video memory guard steps aside only near the limit and comes back after 5 s (up to 30 s if it keeps hitting it).

### Fixes

* **No more "device removed" crashes when a game's HUD source changes** (Resident Evil Requiem switching between its
  HUD-less picture and its HUD layer): a working texture replaced in another format was freed while the GPU could
  still use it.
* A HUD layer the add-on finds can again be rejected when it turns out to be part of the 3D picture.

### Diagnostics

* A crash recorder writes faults, stacks and loaded modules to `FrameWarp\logs\crash.txt`.
* With *Record detailed diagnostics*, **Ctrl+Shift+F8** records a sequence of game frames (a red dot while
  recording), for troubleshooting.
* `ReShade.log` shows the add-on's GPU time per frame; `presenter.log` the GPU submissions per queue and how each
  game's HUD layer is used.

## 2.0.5

HOTFIX for 2.0's character/weapon holding: no more ghost outlines beside guns and characters while turning,
no more doubled red dot in S.T.A.L.K.E.R. 2's sights, guns and bodies no longer torn into parts - and up to
~290 MB less video memory at 4K, with nothing lost.
As with every update, the settings remembered per game go back to the defaults (*Record detailed diagnostics*
stays).

### Character and weapon

* **No ghost outline while turning.** The pixels along a gun's or a character's edge blend it with what is
  behind and took the scenery's share of the turn: a copy of the outline slid off with the scenery
  (Cyberpunk 2077's gun and hand, Resident Evil 2's character, a car's dashboard ornament). They are held
  with what they outline again. Warp error against the game's next real frame, on the pixels that change:
  Cyberpunk 2077 0.091 -> 0.025, Resident Evil 2 0.082 -> 0.020 (40-80% less).
* **No doubled reticle when aiming down sights** (S.T.A.L.K.E.R. 2): a red dot drawn on the sight's glass
  carries the gun's motion at its centre and the scenery's in its glow and ring; the ring and part of the
  sight's frame moved with the turn, a second dot beside the real one. What is on the glass inside a
  sight's window is held.
* **Guns and bodies moved as one piece.** Parts of the same gun or body measured slightly different shares
  of the turn (a gun's sway, flat cloth) and the step that decides "carried by the camera or not" stretched
  the difference - 0.2 here and 0.35 there became 0.07 and 0.74 of the turn: lines broke them up while
  turning (S.T.A.L.K.E.R. 2's rifle, Resident Evil 2's Claire). Now that decision is firm, taken by region
  (what most of a thing does, all of it does), and a character is no longer mixed with the floor next to it
  at the same distance. Warp error against the game's next real frame:

  | Recorded frame | Before | 2.0.5 |
  |---|---|---|
  | DOOM Eternal, gun | 0.0067 | 0.0053 (-21%) |
  | Resident Evil 2, three frames | 0.0221 / 0.0212 / 0.0174 | 0.0200 / 0.0206 / 0.0166 (-3 to -10%) |
  | S.T.A.L.K.E.R. 2, rifle | 0.109 | 0.099 (-9%) |
  | Resident Evil Requiem | 0.0136 | 0.0133 |
  | Cyberpunk 2077 (five frames) | unchanged | unchanged |

  Known: in Resident Evil 2 a seam can still show at the character's waist while turning in place - the
  legs, planted on the floor, really move with it while the upper body follows the camera.

### Video memory (lossless)

Up to ~290 MB less at 4K, with identical output on every recorded frame tested:

* The warp reads the shares of the turn directly instead of a full-resolution mask built from them:
  128 MB less (the mask and its shown copy), same warp time.
* Sight reticle layers (128 MB) are made only the first time a sight is used, in the background - no
  hitch when aiming down sights (Resident Evil Requiem).
* HUD detection's working texture packed into half the size: 32 MB less.

### Diagnostics

* Captures also save the shares of the turn each pixel follows (`capture_N_share.f16`).

## 2.0.0

The two things that showed the most - the HUD and the character/weapon - rebuilt from the ground up, while
spending less GPU time than before. The HUD now comes from where the game draws it in most tested games,
exact from the first frame; characters, weapons and car interiors are moved by how much of the camera's turn
they really follow, instead of being cut out and held. Four more games tested.

### HUD

* **Taken from where the game draws it** (new, on by default: *Use the game's own HUD layer when found*).
  Instead of guessing which pixels are HUD, XPAR finds the step where the game puts its HUD on the picture,
  by what the game does rather than per game, and takes the HUD from there: exact from the first frame,
  and lights, neon or glare next to it are never mistaken for HUD.
  * A HUD layer of its own, blended onto the picture at the end: Cyberpunk 2077, Resident Evil Requiem,
    Assassin's Creed Black Flag Resynced (DirectX 12), DOOM Eternal (Vulkan).
  * A HUD drawn straight onto the final picture: a copy taken right before the HUD's draws is the HUD-less
    picture - S.T.A.L.K.E.R. 2, Hi-Fi Rush (DirectX 12), Resident Evil 2 and Dark Souls Remastered
    (DirectX 11).
* **Learn where the game draws its HUD** (new, on by default): for a game none of the above catches, XPAR
  tries the candidate steps, scores them against the picture and keeps the one that holds the HUD - learned
  once, saved per game (a *Relearn* button in the panel).
* **Checked before it is trusted**: a HUD layer is compared with the upscaler's output (everything of a
  HUD, world-anchored markers too, is drawn over the finished picture; full-screen menus do not count).
  Once it passes, a frame without it is a frame where the game hides its HUD (Requiem). A layer that
  fails is ignored; one that cannot be checked is not used in frames where it covers 90% of the screen or
  more (Resident Evil 4 Remake: the whole picture was held as HUD).
* **No HUD detection where the game hands its HUD over**: up to ~2.4 ms of GPU time per game frame saved
  at 4K.
* Hi-Fi Rush: the HUD no longer warps and judders on fast turns.

### Character and weapon

* **Moved by how much of the turn it follows** (new, on by default: *Character/weapon by how much it
  follows the turn*). Every spot learns, frame after frame, how much of the camera's turn it follows on
  screen, and the warp moves it by exactly that: a third-person character the camera circles not at all,
  the scenery all of it, the ground around the character part of it. There is no held/not-held edge any
  more for a character to split along, and no outline left behind: much steadier characters in Elden
  Ring, Resident Evil 2, Dark Souls Remastered and Requiem's third-person view.
* **Your turns and the rest apart** (new, on by default: *...measured against the turn from your input*):
  a turn from your mouse or stick and a turn the camera makes by itself (a car's steering) are learned
  separately. Cyberpunk 2077: the car's interior stays put while you steer and follows when you look
  around.
* **The camera's movement has a share of its own**: what follows the turn but not walking or driving is no
  longer pushed by them - a gun right after a weapon switch, a car's interior while driving. In recorded
  frames, the warp's error against the game's next real frame:

  | Recorded frame | Before | 2.0 |
  |---|---|---|
  | Cyberpunk 2077, driving | 0.108 | 0.012 (9x less) |
  | Cyberpunk 2077, walking | 0.020 | 0.014 |
  | Cyberpunk 2077, after a weapon switch | 0.020 | 0.016 |
  | DOOM Eternal, at a wall | 0.040 | 0.034 |
  | Elden Ring, Dark Souls, Requiem | unchanged | unchanged |

* **First-person weapons**: Cyberpunk 2077's guns no longer warp (what a gun learned was mixed up with the
  scenery at its distance, a patchwork of 0 and 0.13-0.5 of the turn; now held whole), and DOOM Eternal's gun
  no longer tears after it moves aside at a wall.
* **Hold the whole character** (option): with the share above off, a character the camera follows is held
  as one piece.
* **Wait for the camera model** (new, on by default): the game's own frames are shown until XPAR has learned
  how the camera turns (the first moments of turning; 5 s at most where the camera is estimated), instead of
  a wild camera at the start.
* *Show the mask* tints only what is actually held.

### Performance

Measured on the presenter's GPU (an RX 6600 driving the screen, the game on an RTX 3060 Ti):

* **Character/weapon**: about 4x cheaper than the whole-character passes it replaces, and now worked out at
  half resolution. Motion analysis + share per game frame, first version -> 2.0:

  | Game | First version | 2.0 |
  |---|---|---|
  | Hi-Fi Rush | 1.74 ms | 0.67 ms |
  | Elden Ring | 1.57 ms | 0.61 ms |
  | Dark Souls Remastered | 1.40 ms | 0.53 ms |
  | Resident Evil 2 | 1.35 ms | 0.56 ms |
  | Resident Evil 4 Remake | 1.27 ms | 0.46 ms |
  | DOOM Eternal | 1.24 ms | 0.42 ms |
  | Cyberpunk 2077 | 0.80 ms | 0.44 ms |
  | Resident Evil Requiem | 0.57 ms | 0.21 ms |
  | Expedition 33 | 0.53 ms | 0.21 ms |

* **Warp**: 6-21% less GPU time per refresh at 4K (the plain pixels in a small shader, the rest in the full
  one; same output).
* **Games without DLSS or FSR**: motion worked out from the picture in 1.05 ms per game frame at 4K instead
  of 1.9 ms.
* **Video memory**: Cyberpunk 2077 at 4K, presenter 1.6 GB -> 0.9 GB (textures no longer needed are
  released once the GPU is past them, the HUD layer kept as its 8-bit coverage, no copies the frame does
  not use).
* **Prevent GPU queueing stands aside when the GPU is the limit**: holding a GPU-bound game back only cost
  frames (Elden Ring: ~35 fps with it, ~45 without). It now steps aside by itself, tries again after 20 s
  (twice as long after each try that fails, up to 5 minutes) and comes back if it costs the game 8% of its
  frame rate or less. It also drops straight to the game's own rate when frames queue above it.
* Sight reticles: the full-screen passes run only near a sight's window.

### Warp

* **Forward-splat warp** (new default): every point of the game's frame is placed where the camera now sees
  it, the nearest one winning; what nothing reaches is filled from the scenery behind, continued up to the
  edge of what is in front. Near objects keep their shape and are no longer doubled when strafing.
* **Background memory** also keeps what is behind things that pass in front of the camera (a person walking
  by, a pole), and fills the gaps the warp uncovers with it.

### XPAR frame generation (still not recommended)

* Reworked: whole images between the game's frames, fed through the same path as a game's own frame
  generation (renamed from *Move objects at the display rate*). Still experimental and off by default - not
  recommended yet; the game's own DLSS or FSR 3.1 frame generation remains the way to go where it exists.

### Fixes

* Resident Evil 4 Remake: the depth buffer is found right away (it took about a minute).
* Cyberpunk 2077 no longer hangs while loading with HUD learning on.
* Upscaler data is matched to the right frame in games that render ahead or send no Reflex markers.

### Games

* Newly tested: **Elden Ring**, **Dark Souls Remastered**, **Hi-Fi Rush** and **Resident Evil 4 Remake**, all
  without DLSS or FSR (see the README).

### Diagnostics

* UI probe (Ctrl+Shift+D with *Record detailed diagnostics*): how a game composes its HUD.
* `logs\share.csv` with *Record detailed diagnostics*: what the character/weapon share learns near the camera.
* presenter.log: where the HUD comes from, how the HUD layer check went, the frame cap's tries
  (ReShade.log).

As with every update, the settings remembered per game go back to the defaults (*Record detailed
diagnostics* stays).

## 1.9.1

Red dot and holographic sight reticles stay on the gun, and third-person orbit cameras keep the ground right.

* **Sight reticles held** (new, on by default; "Hold sight reticles" under Keep still, XPAR engine) (#8): a red dot
  or holographic reticle the game draws without depth of its own (Resident Evil Requiem) skipped while turning - it
  was warped with the scenery behind the glass and snapped back onto the gun with each game frame. Inside the
  window the held weapon encloses, what is on the glass (reticle, glow) is now learned as a layer that follows the
  reticle, within a few frames of turning; only the scenery under it is warped. Sights the game draws with depth
  were held already and are unchanged. Works at any resolution and reticle size.
* **"Let the ground around the character move with the orbit" is on by default**: in games where XPAR measures the
  point a third-person camera circles (Assassin's Creed Black Flag Resynced, Red Dead Redemption 2), the ground at
  the character's feet is no longer held still while the camera turns. It acts only while a measured orbit is in use.
* **Red Dead Redemption 2** tested (DirectX 12, DLSS): see the README. The game crashes when the ReShade menu opens
  unless ReShade's Generic Depth add-on is off, also without FrameWarp; the README's Troubleshooting has the fix.
* Diagnostics: presenter.log lists the optional masks a game hands DLSS and FSR and the Streamline buffer types it
  tags; captures also save the learned reticle layer.
* As with every update, the settings remembered per game go back to the defaults (Record detailed diagnostics stays).

## 1.9.0

HDR fixes, big reduction in artifacts around the screen edges and behind warped objects, while also cutting
latency.

### Latency and smoothness

* **New default Auto latency: "Lowest latency without edge fill".** Every refresh XPAR shows the camera as late
  as it can without revealing anything the game has not rendered: the camera as of now (your mouse up to this
  moment) while you aim or turn slowly, falling back as far as one game frame during fast turns, where what the
  warp reveals comes from the game's last two frames (keep Background memory on). Far fewer artifacts at the
  screen edges and behind the character or weapon, at lower latency. The earlier Auto is still there, and so is
  "Camera as of now (edge-limited)" with its "Extra uncovered edge" slider (0: no more edge than Auto) or no
  limit at all.
* **Automatic present lead** (new default): XPAR measures how long its warp takes and renders each refresh as
  late as it still makes it, backing off when a frame misses (2.5-3.5 ms instead of 6). The camera is taken at
  the planned moment before each refresh, so lead changes and wake-up jitter no longer move it. The slider
  remains as a manual setting.
* **No more frames queuing behind a late one:** the newest finished frame is shown at each refresh, so one missed
  refresh costs that refresh only (before, every frame after it could stay a refresh later).
* **Prevent GPU queueing** (on by default, remembered per game; not a frame rate limit you set): XPAR holds the
  game just below the rate its GPU sustains, so no frame waits in the GPU's queue and the game reads input later -
  what NVIDIA Reflex does, for games without it and for AMD and Intel GPUs. It finds the rate by itself and stands
  aside while the game's own Reflex is on (asked from the driver) and during the game's frame generation.
  Direct3D 12 and 11; not Vulkan yet.
* **Latency breakdown** in the XPAR panel and the log: how far behind the displayed camera is, the time from
  XPAR's present to the screen, and the age of the camera when it reaches the screen.

### Fewer artifacts

* **Softer screen edges** (new default, "Uncovered screen edges" in the Warp section): what a fast turn uncovers
  past the frame's edge is a blur of the scenery along it, wider further out, instead of repeated edge pixels
  that streak. The old fill remains as an option.
* **Third-person cameras that circle the character, in games that give DLSS or FSR their motion vectors but no
  camera** (Assassin's Creed Black Flag Resynced): XPAR measures the point the camera turns around and predicts
  turns around it instead of on the spot ("Orbit pivot" in Camera motion: Measured by default, Off, or Manual
  with the Orbit distance slider). It is used only while the turns agree on one point (a first-person camera
  never does), and not where XPAR works out the motion from the picture itself. Games that send their own camera
  are unchanged. Where a measured orbit is in use, a new option (off by default) lets the ground around the
  character move with the orbit instead of being held still.
* The first-person weapon is held still while walking backwards too (DOOM Eternal: its nearest part warped with
  the scenery).
* **Games that hand DLSS full-resolution motion vectors work properly** (DLSS without Streamline tags, no
  "low-resolution motion vectors" flag: S.T.A.L.K.E.R. 2 without frame generation). XPAR read only a quarter of
  them, saw a narrower field of view and learned a camera that barely moved.
* **The mouse model no longer unlearns the mouse.** Stretches where the camera clearly does not follow the mouse
  (inventories, maps, dialogues with the game's own cursor) are left out of its fit, a learned model is only
  refitted with enough usable data, frames a camera estimate cannot explain are not learned from (the panel says
  when the estimate is unreliable), and a poor model is no longer saved. A locked field of view of an estimated
  camera is learned again when it keeps failing.

### HDR

* **HDR fixed** (#7): XPAR follows the game's picture format and colour space while it runs - HDR switched on
  after the game started or from its menus, HDR10 (PQ) and scRGB alike. Before, it kept what the game had when it
  started: HDR shown as SDR (grey, washed out) or scRGB written into an HDR10 output (garish). The colour space is
  read from the swap chain, with no hook.
* HUD detection works in scRGB too (it read bright sky as HUD).

### Panel and settings

* The XPAR panel is reorganised into Camera motion, Latency, Warp and Debug sections; the explanation of each
  option shows when the mouse rests on it.
* **Reset all settings to defaults**: a button at the top of the panel puts every setting back to its default for
  the game (Enable reprojection and the learned camera model stay).
* **More settings are remembered per game**, including Auto latency, Present lead, Keep still, Keep HUD still,
  Warp engine, Orbit pivot and Manual mouse gain. Enable reprojection and the comparison and debug switches are
  not. As before, an update resets the remembered settings to the defaults; Record detailed diagnostics now stays
  as it was.
* The video memory warning also appears when the graphics card itself is almost full, and stays up for 30 s.
* The Output fps figure counts refreshes only.
* Record detailed diagnostics also saves what the game hands its upscaler (`upscaler.csv`), and the DLSS inputs
  are logged whenever they change. Captures continue numbering instead of overwriting earlier ones.

### Notes

* VRR (#3): while FrameWarp shows its frames, a VRR screen runs at its maximum refresh rate: FrameWarp's window is
  always composited by Windows, so VRR cannot follow it (also with G-SYNC for windowed mode). FrameWarp paces
  itself to the screen's refreshes and shows the newest frame at each, so nothing queues at the maximum.

## 1.8.5

* **The HUD stays still with FSR frame generation too.** Games that hand FSR frame generation a picture
  without the HUD (Resident Evil Requiem) get their HUD found exactly from it, every frame, as Cyberpunk
  2077's already was with its Streamline HUD-less picture.
* **FSR frame generation no longer stalls when the game stops sending its depth** (Cyberpunk 2077 with
  FSR frame generation and DLSS: "this kind of frame generation is not supported" until the DLSS quality
  mode was changed). XPAR's fallback for games without DLSS or FSR started then and took the frames frame
  generation's images belong to; it stays off while the game's frame generation is in use.
* Record detailed diagnostics also saves the add-on's call counters once a second (`hooks.csv`).
* **Controller support.** The right stick of a controller (XInput: Xbox pads, or others through Steam
  Input) now drives the reprojected camera, as the mouse does: XPAR learns from the game's own camera how
  fast the stick turns it and the game's response curve, and moves the camera with the held stick between
  the game's frames. On by default (**Controller right stick drives rotation**, remembered per game).
* The presenter starts by itself again in games started with frame generation already on (it had to be
  started from the XPAR panel).
* **Fewer missed refreshes with the mouse too.** The camera model's fit used to run on the presenter's
  render thread every 30 game frames and took long enough to miss a refresh at 120 Hz now and then; it
  runs on its own thread now, in half the time, with exactly the same results.
* **Games without a usable depth buffer work too: camera turns only.** Without DLSS or FSR, XPAR takes the
  depth from ReShade; some games have no depth buffer that belongs to the picture (every one reads empty
  or unrelated). XPAR used to wait for one, or used whatever ReShade had selected, which moved parts of
  the picture by distances that are not there. Now, while no depth buffer stands out, XPAR treats
  everything as far away: camera turns are reprojected exactly (they need no depth), and walking and
  strafing move at the game's frame rate. It keeps looking for a usable buffer and switches to it when
  one turns up, without pausing reprojection while it looks. A buffer ticked by hand in ReShade's list
  is still used as it is. Needs the updated XPAR.fx (the installer puts it in place).
* **New option: Force a borderless window** (off by default, remembered per game), for games that only
  run in exclusive fullscreen, where nothing can be shown over the game. The game stays in a window that
  covers the screen, and is told it is fullscreen (games that check would otherwise keep switching).
  Applies when the game is restarted.
* **Warning when a frame rate cap outside XPAR holds its output back.** XPAR's window is never the
  focused one (the game keeps the keyboard and mouse), so NVIDIA's "Background Application Max Frame
  Rate" caps it, and can cap the game it covers. The XPAR panel now warns when XPAR's output stays well
  below the refresh rate because its presents are held back from outside. The README's troubleshooting
  section explains the fix.
* The presenter GPU priority is remembered per game, like the other saved options.
* Installer: the update question shows the version again ("Update it to 1.8.0?"), and games without DLSS
  or FSR are no longer marked as not working in the game list.

## 1.8.0

* **The game's own frame generation works with XPAR** (DLSS Frame Generation, including multi frame
  generation, and FSR 3.1 frame generation; XPAR engine). It used to be one or the other: with frame
  generation on, XPAR paused. Now XPAR takes each image the game's frame generation makes, right where it
  is made, and over each game frame shows them in turn and then the frame itself - every one of them moved
  to the current camera, as with any frame. Moving objects move at the frame generation's rate, one game
  frame late as frame generation always is; the camera is not delayed. Nothing to switch on: it starts by
  itself when frame generation is on in the game. With NVIDIA Latewarp as the warp engine, XPAR still
  pauses while frame generation is on. The ReShade menu, drawn after these images are taken, shows the
  game's own picture while it is open. FSR 3.0 frame generation (the older FidelityFX SDK) is not taken
  yet: XPAR pauses as before. Multi frame generation up to 6x: with more than three generated images per
  frame, three are shown, spread evenly (6x: the first, third and fifth).
* Frame generation is also recognised from the game's calls to it (DLSS Frame Generation, FSR 3.x frame
  generation), not only from the number of images presented. Where ReShade sees only the rendered frames'
  presents (on some setups), 1.7.0 missed frame generation entirely: it neither paused nor
  warned, and ran on top of it.
* **No GPU work while nothing moves.** A refresh that would show the same picture as the one before (the camera
  has not moved since the game's frame) is no longer drawn or presented at all; the window keeps showing the
  picture. Since 1.5.0 such a refresh still went through the warp shader once per refresh (taking frames in on
  their own GPU queue made the plain copy a full-screen pass), so a still camera cost as much as a moving one.
  A refresh that does show a new frame as it is now copies it with a plain copy, not the warp shader: about
  half the GPU time at 4K (0.2 ms instead of 0.4 ms).
* **The refresh rate is taken from the display**, from its current mode (exactly: 119.88 Hz as such), instead of
  being measured from FrameWarp's own presents. The measurement could lock onto a wrong rate at the start and
  keep it until reprojection was switched off and on again. The presents now only tell when each refresh
  happens; the rate is read again when the game moves to another display or the mode changes.
* Less GPU time per game frame, with exactly the same results: the HUD detection's check against the camera
  motion classifies each pixel once instead of twice, and the final mask reads each pixel's HUD state once
  per tile instead of nine times. The log shows the work on each game frame pass by pass ("game frame GPU by
  pass").
* The XPAR panel warns when video memory is nearly full (Windows leaves FrameWarp too little of it): the game
  and FrameWarp then don't both fit and both stutter. Frame generation needs extra video memory too; once it
  has been off for a few seconds, the textures FrameWarp took its images into are released.
* Games that send their HUD-less picture without a UI layer (Cyberpunk 2077 with frame generation on): the HUD
  is found exactly, every frame, where the picture differs from the HUD-less one, which is also the scenery
  behind the HUD (it fell back to the learned HUD map, which let parts of the HUD move with the camera).
* With FSR in a game that sends its depth and motion vectors through Streamline, the HUD is found from
  the upscaler's output too, as with DLSS (it fell back to the learned HUD map).
* **Move objects at the display rate even without frame generation** (new option, experimental, off by
  default; XPAR engine, games with DLSS or FSR): XPAR's own frame generation for what moves on its own,
  for when the game's is off or not available. Cars, people and everything else the
  game's motion vectors show moving are shown one game frame late and move at the display rate, always
  between two real frames (never guessed ahead), instead of stepping at the game's frame rate; the camera
  is not delayed (the warp shows it at the displayed moment, as before). Each moving pixel goes in a
  straight line in 3D between its two positions (both frames' depth), so things that move with the camera,
  such as a car's interior while driving, stay where they belong; what an object uncovers shows the
  previous frame behind it. The character/weapon kept still by **Keep still** moves at the display rate
  too (its own on-screen motion, one frame late, still not warped with the camera); where the warp fills
  the area beside it from a moving object, the piece it copies moves with that object.
  Replaces an earlier attempt that never reached a release (it left halos around moving objects).
  Shadows (drawn on the ground, with the ground's motion vectors) stay where the game drew them.
* The add-on stays intact until the game's process is gone: the game's DLSS or FSR may still call into it while
  the game shuts down (FSR reconfigures its swapchain then).
* The motion analysis behind the masks, the motion vector scale and the camera check runs for every game
  frame with depth and motion vectors, whatever **Keep still** is set to. Since 1.4.0 it already did, by
  accident of a missing pair of braces; the camera check (1.6.1) relies on it, so it is now on purpose.
  The frame numbers in `motion.csv` were wrong whenever **Keep still** was *Off* (or *HUD only* in a game
  with HUD layers) and could drift by a frame or two otherwise; each fit now carries its own frame.
* The capture key (Ctrl+Shift+D) saves three consecutive game frames (`prev2_`, `prev_` and the current
  one), the HUD-less picture where the game has one, and each frame's camera (`_cameras.txt`). A capture
  is only taken while no newer frame is half taken in, so depth and motion vectors are always the same
  frame's.

## 1.7.0

* **Games without DLSS or FSR, or with both switched off (experimental, DirectX 12 and 11):** XPAR now works
  from ReShade's depth buffer alone. The motion between two game frames is estimated from the pictures themselves (in the presenter,
  on its own GPU queue: no motion vector shader is needed), and the camera from that and the depth. Against
  a game's real motion vectors the estimate is typically within a quarter of a pixel where the picture
  has detail; rain, water and flat areas are recognised as unreliable and left out of the camera
  estimate. The installer adds `XPAR.fx` to the game's `reshade-shaders\Shaders`; the add-on enables it
  itself, and sets up ReShade's depth by itself (below). ReShade has to be able to see the game's
  depth buffer, as for any depth effect. With DLSS or FSR switched on the game's own depth and motion
  vectors are used, exactly as before; switching them on or off mid-game hands over by itself.
* The game's depth buffer is found automatically for the ReShade path: each depth buffer of the
  picture's shape, whatever its size, is selected in turn and the one whose depth belongs to the picture
  is kept (ReShade's own pick skips a scene rendered well below the picture's size and can settle on the
  wrong buffer; ticking the right one in its list did not last beyond the session). A buffer ticked by
  hand is respected. Every step is written to ReShade.log.
* A game whose depth buffers read empty by the end of the frame (it clears them first) is recognised -
  only while a 3D scene is being drawn and the picture moves, so never in a menu or a loading screen -
  and ReShade's "Copy depth buffer before clear operations" is switched on; the panel asks for one restart.
* Which way round the game stores its depth is found out too: ReShade's "reversed" depth setting no
  longer has to match the game for XPAR.
* Games whose camera XPAR estimates (no camera data from the game): the nearby scenery could start
  jumping between refreshes while the distance stayed smooth, after a frame with next to no depth in it
  had thrown the estimated position millions of units away (its steps were then coarser than a frame's
  move). Such moves are refused, and the position starts again from zero before it gets far.
* The field of view XPAR learns (games that give no camera) is judged by the camera's turn and move
  together. Judged by the turn alone it came out far too wide under a high third-person camera (the ground
  a few metres away moves with the camera's orbit), and never settled: the nearby ground shook, and the
  motion vector scale kept being learned again.
* **DirectX 11 games** (experimental): the game's frames reach the presenter through textures and a
  fence shared with the game's DirectX 11 device (Windows 10 1703 or later). Without DLSS or FSR data,
  as in DirectX 12 games: ReShade's depth and XPAR's own motion estimation.
* The ReShade path (no DLSS or FSR): frames are timed at the game's steady pace instead of when they
  were presented (an uneven presentation made the warp's camera speed jump: shaking, e.g. RE2), and only
  the parts of the picture whose motion XPAR is sure of can count as moving on their own (under TAA or in
  dark areas, the guessed motion of the rest was mistaken for movement and warped along: wobble).
* The ReShade path (no DLSS or FSR): the camera put together from the picture's motion is kept level
  and eases back from drifting up or down (it tipped over within minutes: the view swung and the mouse
  calibration ran away), a frame whose motion cannot be worked out keeps the motion of the one before
  instead of stopping the camera dead, and "Auto" latency shows the view a whole game frame behind
  (the camera estimated from the picture cannot be carried ahead as well; RE2 went from shaking to steady).
* The capture key (Ctrl+Shift+D) saves two consecutive game frames. It and the marker key (Ctrl+Shift+M)
  now only work with **Record detailed diagnostics** ticked: pressed by accident, a capture froze the
  game for a second.

## 1.6.1

* **The game's camera is checked against its motion vectors.** Some games send camera data through
  Streamline that does not describe how the picture moves (Assassin's Creed Black Flag Resynced): the
  image warped wildly, or not at all. While the camera moves, XPAR now compares the game's camera with
  the game's own motion vectors; when they never agree, the camera is estimated from the motion vectors
  instead, as in games that send no camera. The verdict is remembered per game until the next update,
  and taken back if the estimate does no better. Nothing to set; the XPAR panel says when the camera is
  estimated.
* Games that send a Streamline camera but whose depth and motion vectors do not reach the Streamline
  hooks: they are taken at the DLSS call instead.

## 1.6.0

* After an update, the settings remembered per game are reset to the defaults on the first launch (the
  ReShade log says so), so every improvement to the defaults applies right after installing.
* **Keep still what the camera turns around (third-person)** (new option, on by default, remembered per
  game): over-the-shoulder cameras circle the character, so it barely moves on screen while the room
  swings around it, and the warp broke it up (Resident Evil Requiem, Expedition 33). What moves less than
  a fifth of what the camera's turn alone would move it is now kept still while turning.
* **Background memory for uncovered areas** (new option, on by default, remembered per game, XPAR
  engine): the scenery last seen beside the character or weapon is remembered for up to a second, so
  when the camera turns the area the warp uncovers shows what was there instead of stretched edge
  pixels. Costs about 80 MB of video memory at 4K and about 0.1 ms of GPU time per game frame, on the
  intake queue.
* **Stretch around character/weapon** (new setting, 0-32 render pixels, 1 by default, remembered per
  game, XPAR engine): the scenery beside the character or weapon follows the warp less and less towards
  it, so what the warp uncovers there when strafing or turning is covered by slightly stretched scenery
  instead of streaks, and the outline its motion vectors miss stays with it instead of smearing away.

## 1.5.0

* **Steady refresh rate in demanding games:** with the XPAR engine, new game frames are taken in on their
  own GPU queue while the warp keeps showing the previous frame, so the several milliseconds of HUD and
  mask work per game frame no longer make refreshes late (DOOM Eternal, Resident Evil Requiem now hold
  120 Hz). Uses about 50-100 MB more video memory at 4K. Latewarp and *Present lead* 0 keep the single
  queue.
* **Find the HUD** (replaces the *Find the HUD from the upscaler output* checkbox, remembered per game):
  the new default, **Upscaler output + camera motion check**, finds the HUD from the upscaler's output
  and leaves out what is seen moving with the world when the camera turns, so bright lights, neon and
  effects drawn after upscaling keep warping. *From the upscaler output* and *Learned from camera
  motion* remain; without an upscaler output the learned detection is used.
* **Fill behind the HUD from the upscaler output** (new option, on by default, remembered per game, XPAR
  engine): the scenery the HUD covered is shown from the upscaler's output when the camera turns, instead
  of a smeared trail.
* **Keep near-camera motion still** (new option, on by default, remembered per game): turn it off if
  the floor near the camera is kept still while strafing.
* Estimated camera: a first-person weapon no longer counts as scenery when working out the camera's
  movement. It made up a small camera move tied to turning, which left holes in the weapon's mask,
  held parts of the nearby floor, and could get the strafing direction wrong.
* A weapon or character close to the camera whose motion only slightly differs from the camera's is now
  kept still too (it could show holes in the mask).
* Vulkan: frames are copied only after the game has finished drawing them (the lower part of the picture
  could come from another frame, and the ReShade menu could flicker).
* **Vulkan support** (tested with DOOM Eternal, DLSS): depth, motion vectors and the frame are passed
  from Vulkan games to the presenter. The installer recognises games that use ReShade's Vulkan layer
  (a ReShade.ini next to the game's executable, no ReShade DLL).
* The camera model keeps what it learned while the mouse barely moves (menus, standing still, the
  ReShade menu open) instead of dropping the mouse input until it is learned again.
* See-through HUD panels stay held with the camera motion check: the scenery moving behind them could
  make parts of them look like world and warp (doubled numbers, HUD colours in the gaps around the weapon).
* Estimated camera: the camera shook when facing certain parts of a room after a few minutes of play (its
  sense of "up" slowly drifted); it now follows the drift. In menus before any turning the estimated camera
  no longer warps slightly.
* The mouse is no longer applied while the game's camera clearly does not follow it (menus with a cursor
  the game draws itself). Low mouse sensitivity and gamepads are not affected.
* Returning to a game's main menu no longer freezes the view until alt-tab (games whose frame numbers
  start over there).
* The presenter writes its log, recordings and camera profile in the background: a slow disk no longer
  costs refreshes.
* **Ctrl+Shift+D** (development) also saves depth, motion vectors, the masks and the fill behind the HUD.
* **Show the mask**: green (HUD being learned) only with *Learned from camera motion*.

## 1.4.0

* **No NVIDIA RTX GPU or DLSS required any more:** FrameWarp works with DLSS and with AMD FSR, and its own
  warp engine runs on any DirectX 12 GPU (tested on NVIDIA; AMD and Intel untested).
* **NVIDIA Latewarp is optional.** The installer no longer asks for `nvngx_latewarp.dll`; with it,
  Latewarp can be chosen in the **Warp engine** setting, which is locked to XPAR's engine otherwise.
* The installer recognises FSR games too.
* **Record detailed diagnostics** (new option, off by default, remembered per game): the frame-by-frame
  recordings in the logs folder are only written when it is on. `presenter.log` is always written.
* The ReShade panel, tab and add-on are now called **XPAR** (xPoiler's Asynchronous Reprojection).
  File names, folders and settings are unchanged.
* **FSR support** (FSR 3.0 and 3.1 tested; FSR 4, and FSR 2 where the game ships its DLL, should work
  but are untested): FrameWarp reads the depth and motion vectors FSR is given.
  Games that still send their camera through Streamline with FSR (Cyberpunk 2077) keep their own
  camera; otherwise FrameWarp works out the camera's movement from the motion vectors. Switching
  between DLSS and FSR in a game's menu is followed on the fly. **Find the HUD from the upscaler
  output** now works with FSR as well. (FSR built into a game's executable, like Cyberpunk 2077's
  FSR 2.1, cannot be reached; FSR 2 is supported where the game ships its DLL.)
* **XPAR warp engine** (new **Warp engine** setting, now the default): FrameWarp's own warp, also used
  when NVIDIA Latewarp is not available. It uses depth, so near and far objects move apart correctly
  when you strafe, keeps the HUD and character/weapon still like Latewarp, costs less GPU, and does no
  work at all while the camera stands still. NVIDIA Latewarp stays available in the setting.
* The ReShade menu stays visible while moving the mouse (Clair Obscur: Expedition 33): FrameWarp pauses
  warping while the menu is open and ignores the mouse meanwhile.
* Estimated camera (games without their own camera data):
  - zooming is no longer taken for moving forward or back;
  - it follows games whose depth runs the standard way round;
  - the field of view a game reports is checked against the picture, because some games report the
    horizontal one. Resident Evil Requiem with FSR was choppy in fast turns because of this.
* **Lighter on the GPU:** FrameWarp keeps its copies of the game's picture in the game's own format
  (half the memory traffic for 8- and 10-bit games, the same picture), no longer copies the previous
  frame while the HUD comes from the upscaler output, and no longer stalls the GPU mid-frame when it
  estimates the camera (FSR could miss the odd refresh because of this). HUD detection from the
  upscaler output is about 20% cheaper for the same result, and textures a game does not use (HUD
  layers, the empty UI layer) are no longer allocated (about 200 MB less VRAM at 4K). The log now
  shows every 10 seconds how much of the GPU FrameWarp uses and on what.
* Game folders that only administrators may write to (some launchers install games that way): the
  installer says to run it as administrator, and FrameWarp keeps its logs and calibration in
  `%LOCALAPPDATA%\FrameWarp\<game folder>` instead.
* Installer: DLSS games without Streamline are recognised (no more "Streamline not found" warning).
* If ReShade refuses to load the add-on, the reason FrameWarp can see is written to
  `%LOCALAPPDATA%\FrameWarp\addon-init.log`.

## 1.3.0

* **Returnal support**, and games that call DLSS directly without NVIDIA Streamline: FrameWarp reads
  DLSS's depth and motion vectors and works out the camera's movement from them (no launch options
  needed).
* **Frame generation safeguard:** FrameWarp and frame generation (DLSS, FSR or XeSS) do the same job and
  cannot be combined. When a game has frame generation on, FrameWarp now pauses, leaves the game
  untouched and says so in its panel; it resumes by itself when frame generation is turned off.
  Before, the picture could freeze or break up.
* **Keep still** dropdown: HUD + character/weapon (default), HUD only, character/weapon only, or off.
  Character/weapon detection now works in every game, including games with their own HUD layers
  (Clair Obscur: Expedition 33), and also holds a third-person character that stays put on screen
  while the camera turns. Objects moving on their own keep warping.
* New option **Find the HUD from the DLSS output** (off by default, remembered per game): the HUD is
  found in every frame by comparing the final picture with DLSS's own output, which has no HUD. No
  learning, and it follows HUD that fades in and out. Excellent in Resident Evil Requiem and Returnal;
  in some games bright lights and neon may be kept still too, so check it with **Show the mask**.
* **Show the mask** (debug): tints what is kept still.
* Smoother output: new game frames are prepared between display refreshes instead of inside one, so
  taking in a frame no longer makes the output miss a refresh.
* FrameWarp steps aside in menus and loading screens that skip the game's usual rendering.
* Fixed: on displays with Windows scaling (laptop screens at 125-150%) the overlay showed only the
  top-left part of the picture, enlarged.
* The FrameWarp panel warns when Windows' hardware-accelerated GPU scheduling is off on the game's
  GPU. Without it, the output may not reach the refresh rate.
* Installer: the game list shows which FrameWarp version is installed, and it asks before replacing an
  existing install (it says so for the same version or a downgrade; `-Force` skips the question).
* Installer: updates are safer. Staged copies of the add-on (RE9's `_storage_`) are replaced too, and
  a presenter left running from a crashed game session is stopped instead of blocking the update.
  Logs, calibration and the Latewarp DLL are kept.
* README: explains why an RTX GPU is required.

## 1.2.0

* **Cyberpunk 2077 support.**
* **HUD and first-person weapon detection** for games that don't provide HUD layers (Cyberpunk 2077,
  Resident Evil Requiem). It's on by default and keeps both unwarped:
  * the weapon and hands are recognised by their motion (they move with the camera);
  * the HUD is recognised by what stays put on screen while the scene moves under it. That includes
    HUD that appears only when needed and a crosshair over nearby walls; semi-transparent panels are
    held by their edges and may still move slightly. Moving or repeating scenery is not mistaken for
    HUD.
* **Auto latency** is the new default: 1/2 game frame, or 1/4 in games without HUD layers.
* Fixed: the view fighting the game's camera when it zooms, for example when stopping aiming while
  walking backwards in Resident Evil Requiem.
* Installer: finds the `Engine.ini` of Unreal Engine 4 games too, including ones stored under an extra
  store folder.

## 1.1.0

* **Resident Evil Requiem support** (requires REFramework).
* Works with right-handed engines such as RE Engine: the camera axis convention is now read from the
  game's projection, which fixes a doubled, smeared image during camera motion there. Unreal Engine
  games behave exactly as before.
* The add-on also finds the presenter next to the game's executable. This fixes "presenter not
  found" in games that load their DLLs from a staging folder (RE9's `_storage_`).
* Installer: double-click `install.bat` or `uninstall.bat` to choose the game from a numbered list of
  detected Steam games, or type a folder for non-Steam games.
* Installer: picks the live ReShade when a mod manager keeps backup copies. Uninstall also removes
  the add-on copies a game makes in its staging folder.
* The "presenter failed to start" message now shows the Windows error and the paths that were tried.

## 1.0.0

First release.

* Camera motion at the display's refresh rate, reprojected with NVIDIA Reflex 2 Frame Warp from the
  game's Streamline data.
* Camera prediction from the game's camera history and raw mouse input, with automatic calibration.
* Depth-correct parallax for camera movement (third-person orbit, walking), and a HUD that stays
  still.
* Auto latency at 1, 1/2 or 1/4 of a game frame, and frame pacing locked to the display.
* Safe when the DLSS preset (render resolution) changes during play.
* An installer that finds the game's ReShade, sets up Unreal Engine games, and uninstalls cleanly.

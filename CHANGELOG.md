# Changelog

Notable changes to `deki-rendering`. Engine and editor changes are in the
[engine changelog](https://github.com/dekiengine/deki-engine/blob/master/CHANGELOG.md).

A package's `minEngine` names the engine version it needs. Before 1.0 a
breaking change bumps the minor across the editor, the engine and every
package together, so a package with no changes of its own is still released
alongside one that has them.

## Unreleased

### Changed
- **Games in a browser, and every game drawn by the GPU, leave the processor far
  more idle.** With the 2D on the GPU the frame buffer is usually blank, and all
  of it was still converted each frame to find that out. Blank rows are now seen
  as they are, without converting them.
- OpenGL is asked for errors every 64th frame, and not each one: a browser stops
  until the GPU has answered.

## 0.72.0

### Added
- **Pictures of 256 colours** (`PixelLayout::Index8`, `Source::palette`): a byte
  a pixel, a third of the memory of a 24-bit one to keep and to read. Any part
  of one draws at any size, on every screen format. A chip with a faster way for
  a row of them registers it (`QuadBlit::RegisterIndexedRow`).
- **Rows brought to fast memory ahead of the CPU** (`RegisterFetchRows`): while a
  strip is drawn, a platform's DMA fetches what the next one reads, for every
  picture that reads it, drawn at its own size or another.
- **Strips shared by two cores as they come free** (`RegisterSharedRows`): one
  core sends the strip before while the other already draws.
- **A pass that writes no pixels itself says so** (`RenderPass::DrawsOnlyInBlits`).
  Where all do, no whole frame is kept in memory for recording: 2.7 MB at
  1280x720 in 24 bits.
- `Upscale.h`: pictures drawn as half or a quarter of their pixels and the rest
  worked out from those, for deki-3d.

### Changed
- **A frame redrawn in part records only that part**, from what was found while
  looking for the changes, so the rest of a full screen costs it nothing.
- The clear is left out where an opaque picture covers it.
- **Every picture is drawn fast on every screen.** Only 16-bit screens had
  fast loops for most pictures; 24-bit and 32-bit ones and see-through layers
  went a pixel at a time. One set of loops now draws any picture format onto
  any screen format, at any size, turned, flipped, tinted, faded, keyed or
  dithered. The pixels are the same as before.
- **Pictures packed as runs, and scaled pictures kept, work on every screen.**
  `QuadBlit::BlitRuns` takes the target's format, and `Source::cacheScaled`
  applies to every target and to RGB888 and RGBA8888 pictures. A picture drawn
  smaller from a smoothed source is now averaged on these too, as it was on
  16-bit screens.
- **A chip's blender draws on 24-bit screens too, and in frames drawn on two
  cores.** Fades on a 24-bit screen go to it, as do large 16-bit pictures,
  which it converts. Frames recorded and played back on two cores never went
  to it before, on any screen (`QuadBlit::PlayStrip`). A platform says that its
  blender draws RGB888 with the last argument of `RegisterRectBlend`, and
  reads `RectBlend::targetRgb888` and `sourceBytes`.
- `DrawView::fullColour` tells content that makes its own pixels whether the
  frame has 8 bits a colour channel.

## 0.71.0

### Changed
- **A list that scrolls is moved, not drawn again.** 0.70 moved one solid
  picture that slid (a page). Now every solid picture that moved by the same
  is moved, each with what lies on it: the tiles or rows of a list. Tiles cut
  off by the list's own clip move too. On a page of one colour the whole list
  moves as one block, gaps included, and only what comes into view is drawn;
  on any other page the gaps are drawn too, and the display has to move
  several blocks at once (`IScanOrderedDisplay::MoveBlocks`, a MIPI-DSI panel
  today); others get the list drawn as before.
- **Finding what changed is quicker while things move.** A renderer that is
  where it was but for whole pixels is not measured from its picture again.
- **The tables a fade is blended with leave internal RAM alone when it is low.**
  On a board with PSRAM they go there once less than 96 KB is free. They are
  never given back, and took the memory a WiFi driver needs for its packets.
- **A translucent column stretched across is drawn a row at a time**
  (`Source::stretchWidth`): the light along a card's edge, a soft shadow.
- **A popup opens without drawing the page under it again.** Something large
  that is new on top, see-through or not, is drawn over the frame shown, on a
  display that can read it back (`IScanOrderedDisplay::ReadShown`, a MIPI-DSI
  panel today). Only where the page changed in the same frame is it drawn too.
- A renderer of your own that moves blocks answers `MovedBlocks` (a list) in
  place of `MovedBlock` (one).

## 0.70.0

### Added
- **A camera can keep a layout whole on a narrower screen**
  (*Ortho Least Width*): where the width would be cut off at the sides, it is
  all shown smaller instead. One layout made for 1024x600 then fits 800x480,
  480x320 and 320x240. Off (0) by default, so nothing changes by itself.
- **Pictures with a filter stay smooth when drawn smaller, on a board too.**
  An image set to *Bilinear* or *Trilinear* is averaged down to the size it is
  drawn at, so an icon's thin lines no longer come out broken. It is done once
  for each size and kept. Images set to *Point* (pixel art, the default) are
  drawn as before.

### Changed
- **A page that slides is moved, not drawn again.** When a solid picture is
  drawn as before but some whole pixels away (a sheet sliding over a page),
  a display that can copy from the frame it shows moves those pixels, and
  only the edge that comes into view is drawn.
- **What is covered does not count as changed.** A change that a solid
  picture drawn later hides whole is not drawn: switching a page off or on
  under another costs nothing.
- **A scrolling list no longer redraws the whole screen.** Changed areas
  that overlap were counted twice towards "most of the screen changed".
- **Smaller copies of pictures are kept half an hour** after they are last
  drawn, and made several times faster on a board; a page come back to no
  longer stalls while they are made again.
- Filling a row with one colour and drawing turned pictures are faster on
  32-bit processors.
- **What a solid shape hides is not drawn.** A filled shape in a solid colour
  (a card, a panel, a button) now counts as covering what lies behind it, as
  opaque pictures already did, and is filled instead of read from its mask.
  A part of the screen wholly under one is not cleared first either.
### Fixed
- **A picture drawn smaller stays rough no more.** A filtered picture over
  64 x 64 is sampled the first frame it has a size and drawn from its
  averaged copy after; where only what changed is redrawn, nothing drew it a
  second time while it sat still, so thin lines stayed uneven. It is now
  drawn once more, a frame later.
- **An icon could show another icon's picture on the ESP32-P4.** The copy
  the chip's blender reads outlived the scaled picture it was made from, and
  was drawn for the next one that got the same memory.

## 0.60.1

### Changed
- Examples and hints show the device at `192.168.1.50`, a typical home
  network address, in place of one from the developer's own network.

## 0.60.0

### Added
- **The editor's Scene View draws only the edges a pan uncovers.** The
  package gives the editor a way to draw parts of a picture exactly as the
  whole picture draws them, the same way a board redraws what changed.
  Nothing changes on a device.
- **A display's strip buffers are taken when the strip height is chosen**
  (`IScanOrderedDisplay::ReserveStripBuffers`), before the game starts. Taken
  at the first frame, they could find no internal memory left once WiFi had
  started (it takes about 95 KB), and nothing was drawn.
- **Pixel Snap is on the camera, and no longer on each object.** One switch
  for everything the camera draws: on (the default) rounds to whole pixels,
  off leaves sprites, particles and tilemaps where they are between pixels.
  Pixel Perfect still snaps everything. The *Pixel Snap* of each sprite,
  text, shape, gradient, mesh, particle emitter and tilemap is removed, and
  a scene that had it off on some objects now follows its camera: turn the
  camera's off to keep them moving smoothly.
- **A picture is drawn between pixels with the camera's *Pixel Snap* off.**
  Its position's part of a pixel is no longer dropped, so something that
  moves across the screen moves smoothly instead of stepping a pixel at a
  time. Turned or not; one not turned needs a filter other than Point, and
  is drawn by the slower filtered blit while it is between pixels. One that
  lies on a whole pixel (within 1/64) is drawn as before, by the fast blits.
- **A filtered picture is smoothed whatever it is and whatever it is drawn
  on.** Turned (or between pixels), only an RGB565 picture on an RGB565
  target was; one with a key colour, flips, a stretch or ordered dither,
  and every other picture or target format, was read by its nearest pixel.
  Now all are. A key colour's pixels count as clear, so none of the key
  shows along the edge.
- **The filtered turned blit is about a fifth faster** inside a picture,
  where the four pixels it mixes are all opaque or all clear.
- **A platform's hardware can draw the fades.** `QuadBlit::RegisterRectBlend`
  takes a function that blends a rectangle of a picture over the target at
  one alpha (`QuadBlit::RectBlend`); a picture drawn partly see-through at
  its own size is handed to it, and the CPU draws whatever it does not
  take, exactly as before. A plain RGB565 picture goes from its own pixels.
  A picture in a colour, with an alpha of its own or kept as runs goes from
  a copy the blender can read, made over the frames after the fade starts
  (never on its first frame, and only so many pixels a frame). A copy is
  kept two minutes after its last use, so what faded once fades again
  without being made again, and dropped when the picture goes or to stay
  within the memory given at registration (the oldest first; up to 384
  pictures). A picture with an alpha of its own goes to the blender at
  full strength too, not only while it fades. `BlendCopyBytes` and `BlendCopyEntries` say
  how much is kept. The Render Profiler shows these as "Picture drawn
  partly see-through by the chip's hardware", and counts the blends left
  to the CPU with the reason, the copies kept (pictures and KB) and those
  dropped to make room.
- **The Render Profiler measures only the slow frames.** `Only slow frames`
  with a length in milliseconds counts the frames that took at least that
  long and nothing else: what a fade or a scroll costs in a game that is
  otherwise smooth, which an average over every frame hides. In code,
  `RenderProfiler::OnlyFramesSlowerThan`.
- **The Render Profiler's window in four tabs.** How long the frames took
  (average, a second, the slowest) in a sentence, then Objects, Drawing (each
  kind of drawing in plain words, its time and what it costs a pixel),
  Slowest Frames (the five slowest and the three objects that cost the most
  in each, with a button to measure only frames like them) and Counters.
  `RenderProfiler::TakeFrameTimes` and `TakeSlowFrames` give the same to
  code.
- **Counters.** `RenderProfiler::Count("a name", amount)` counts how often
  something happens while the profiler is on; the window and a board's
  report show each a frame and in all. Nothing is counted while it is off.
- **The frame's hand-over is a stage of its own**, "Finish frame"
  (`RenderProfiler::kFinish`): a display given a frame in strips copies in
  what no strip brought and may wait for its panel.
- **The blitter's paths tell a fade from a tint.** `TintRowsFaded`,
  `RunRowsTinted`, `RunRowsFaded` and `SmoothRotatedRows` are counted apart
  from `TintRows`, `RunRows` and `RotatedRows`.

### Changed
- **A renderer that did not move is not measured again.** Finding what
  changed keeps what it found for each renderer: one at the same place, under
  the same clip, with the same content is taken as found, and its area,
  cover and signature are not worked out again. Most of a frame's renderers
  are. A profiled frame is measured the same way, so its times are the
  game's own.
- **A fade blends through tables.** A picture drawn at an alpha tint blends
  its opaque pixels through tables made for that tint and alpha (kept for
  the last six) once four thousand pixels have been blended with it: the
  same pixels as before, about a fifth faster on an ESP32-P4.
- **A group with nothing to draw in a strip is passed over whole.** The
  plan's area of an object now takes in its children's, so a strip (or a
  part of the frame redrawn) skips the group instead of setting it up and
  asking each child: 2 ms a frame less in a scene of 150 objects redrawn in
  twenty parts on an ESP32-P4.
- **Long opaque runs are copied a word at a time whatever address they are
  at.** A run's pixels start where its counts end, three times in four not
  a whole word from the row they are copied to, and the C library then
  copies a byte at a time.

- **The Frame Debugger takes a board's frames over its serial port.** A
  development build on a board with no network (an ESP32) answers the
  editor on its serial console, so the Frame Debugger window (a port such
  as `COM7` for the device) and `device_frame` (`port`) take its frames
  apart, with each step's CPU time as the board measured it. A frame drawn
  in strips is drawn whole for it, then strips go on. The board sends each
  step as it draws it (`FrameDebug::StreamTo`), its pixels compressed
  without loss (`EncodePixels`), so it never holds the frame: a 1024x600
  frame of 175 steps came in 25 s at 921600 baud.
- Code moved off C idioms, with no change in behaviour: `[[maybe_unused]]` in
  place of `(void)x`, `()` in place of `(void)` in parameter lists, no
  hand-written `!=` where C++20 makes it from `==`, `std::unique_ptr` in place
  of `delete` on each error path, `std::array` in place of a C array of pairs.

### Changed
- A frame taken apart compares each step in the frame's own format and
  turns only what changed into RGBA, rather than the whole picture at
  every step.

### Fixed
- **Blend tables go to PSRAM once internal RAM is full.** Each one internal
  RAM had no room for was refused and logged, about 40 ms over the serial
  port, every time a new tint faded: on the CrowPanel with WiFi on, twenty
  stalls in two minutes. Internal RAM is asked once.
- Tests: fades with internal RAM full, their tables in PSRAM and internal
  RAM asked once (`BlendTablesMemoryTests.cpp`).
- **Development builds compile for 2D-only boards.** The device tweaks'
  `move`, `turn` and `where` used the third axis, which a 2D board's
  objects lack. They now exist only in 3D builds.

## 0.50.1

### Added
- `IScanOrderedDisplay::WillPresentWholeFrames()`: rendering calls it once
  set up for whole frames, before a scene loads, so a display can make the
  buffers it sends them through while the memory is still there.

### Fixed
- **Builds for a Pico again.** The Render Profiler's GPU spans and the GPU
  counters list locked with `std::mutex`, which the Pico SDK's C++ library
  does not have, so every PicoCalc build failed. Where there are no threads
  the lock does nothing.

## 0.50.0

### Added
- **Shader Cost window** (Tools > Rendering > Shader Cost): where a package
  measures shaders for a GPU (deki-mali for Mali), what each program of the
  `.shader` selected in the Asset Browser costs there: cycles a pixel and a
  vertex, registers, thread occupancy, bytes spilled and 16-bit math. The GPU
  picked first is the one the project's boards name (a platform's `gpu`
  option). A `.shader`'s Inspector lists the programs it compiled to and
  opens the window. `shader_cost` gives agents the same. Packages measure
  through `ShaderCostSource` (`editor/ShaderCost.h`).
- **The GPU's own counters in `device_timing`**: where a package reads a
  GPU's hardware counters (deki-mali on a Mali), a development build's
  measurement also says what the GPU did a frame: busy cycles, pixel and
  vertex work, pixels shaded per screen pixel, triangles, memory read and
  written. Nothing to set up in a scene: packages add a `GpuCounterSource`
  (`GpuCounters.h`) when linked in, and nothing is read until a measurement
  asks.
- **`move <path> x y z`**, a device tweak: puts an object at that place in
  the world on a development build, as `hide`, `show` and `set` change it.
- **More device tweaks**: `turn <path> <x> <y>` turns an object (a camera's
  pitch and yaw, in radians), `where <path>` says the `move` and `turn`
  lines that put it back, a name with spaces goes in double quotes, and
  `set` takes one part of a vector as `field.x`, `.y` or `.z` (a Mesh's
  `shaderParams.z`).
- **`device_screen`**: an editor tool that saves what a development build's
  screen shows on a device as a PNG, over the Frame Debugger's link (its
  `screenshot` command): the frame as the window shows it, read before the
  swap, or the engine's frame buffer without OpenGL.
- **Worker contexts**: `GLContext::StartWorker` makes a context sharing the
  display's on the calling thread, to compile in away from the frame, where
  the display's host gives one (`Host::startWorker`, `endWorker`;
  `OffersWorkers`); and `GL::Finish`.
- **Ambient light by sky and ground**: an ambient Light's Sky And Ground
  lights what faces up in its colour and what faces down in its new Ground
  Color, blended by how far a surface faces up (`Light::FromBelow`). 2D is
  lit by the two halfway.
- **Frame Debugger** (Tools > Rendering): one frame of the Play view taken
  apart step by step: each renderer, pass and clear in the order it drew,
  the picture as it was after any of them with what it changed outlined,
  and what drew it. `FrameDebug.h` takes the frame; a package says what it
  drew with `FrameDebug::AddStep`, into the frame or a picture of its own.
  A step can carry its draw calls and what the GPU took for each
  (`FrameDebug::TimeLastStep`): the list then has a GPU ms column, a chosen
  step opens into its draw calls, and Costliest First puts the dearest at
  the top. Each step has the CPU's time too, which is what the 2D takes in
  a frame taken apart. Taking a frame pauses the game on it until Continue,
  as in Unity; taking another while paused draws one more frame.
- **The Frame Debugger on a device.** A development build (`DEKI_DEVELOPMENT`)
  keeps the Frame Debugger and listens on the device's own loopback address
  (`FrameDebugLink.h`, port 47821). The window's Device source reaches it
  through an SSH tunnel, as installs do, so nothing is open on the network:
  take a frame there and it pauses the game on the device, comes back with
  its steps, pictures and the GPU time of each draw, and Continue lets the
  game go on. `FrameDebug::Pack` and `Unpack` carry a frame as bytes.
  Winsock is linked on Windows for it.
- `GLPresenter::KeepFrameWhenShown` keeps the frame's depth too, when given
  a framebuffer for it (deki-3d's `uLastFrameDepth`), and keeps the frame
  before 2D is drawn over the meshes (`KeepFrameNow`): water reflecting the
  screen showed an FPS counter and menus.
- **Profiling scopes** on the render system's paths, the 2D renderer and each
  render pass on each object, by the pass's name: the editor Profiler's
  Timeline shows where the frame's render time goes.
- **`GL::TexImage3D`**, optional, for array textures (deki-3d).
- **Where the GPU ran each stage.** For a timeline, `GpuTimer` timestamps
  each stage on desktop OpenGL 3.3 and puts it on the CPU's steady clock:
  `RenderProfiler::WantGpuSpans` and `TakeGpuSpans`, apart from the rest of
  the render profiler. The editor's Profiler draws them in its Timeline.
  `GL::QueryCounter` and `GL::GetInteger64v`, optional, desktop only.
- **What the GPU spends on each stage of a frame.** While the render
  profiler is on, `DekiGL::GpuTimer` times the 2D, its uploads, layers and
  lights, and showing the frame with timer queries, read a few frames late so
  nothing waits: `RenderProfiler::TakeGpu`. The Render Profiler window shows
  them above its table for the Play view. Desktop OpenGL 3.3, or OpenGL ES
  with `EXT_disjoint_timer_query`, from 120 frames in: the Mali-G31's driver
  faulted GPU jobs when a game's first frames were timed.
- **Versions of a shader use.** `ShaderUse::defines` are set for every
  program of the use, so two uses with the same hooks and text and different
  defines are two versions of one program, both compiled for every `.shader`
  that has the hooks. deki-3d's `mesh` and `mesh-cutout` are one.
- **A splash screen with the Deki logo.** The `splash` feature shows the
  logo when the game starts, before its startup scene: the icon falls in
  with its eyes squeezed shut, lands, opens them and blinks, the landing
  makes the letters jump, and the logo fades to black; the startup scene
  loads 1.7 seconds after it first shows. It is off until a project turns
  it on in its build features, and a build without it leaves the splash
  out. The icon is drawn from the brand's shapes and the letters from
  masks of about half a kilobyte, so it adds almost nothing to the
  firmware; while it plays it uses about 19 KB of RAM, freed when the game
  starts. It is drawn at a whole-number scale for the screen (2x from 640
  by 480, and so on). The engine opens it through `Deki::BootSplash`.
- Scaled sprites onto RGB565 at a whole-number scale (2x, 3x... up to 8x),
  flipped across or down or not, take a path of their own
  (`WholeScaleRows_RGB565`): each source pixel is decoded and tinted once for
  the block it covers, and a source row's runs are worked out once for every
  target row it covers; opaque stretches are copied, translucent pixels
  blended. The same pixels as before (checked against the pipeline at 2x,
  3x, mixed scales, flipped and clipped). On an ESP32-P4 the farm's 2x
  sprites went from 13 to 9.8 ms. Every RGB565 board takes it; not yet
  measured on the T-Deck.
- `QuadBlit::RegisterParallelRows`: a platform with a core to spare draws the
  lower half of a large blit's rows there while the calling core draws the
  upper half, for the copy, tinted, scaled, whole-scale and blended row paths
  onto RGB565. Rows never overlap, so the pixels are the same (checked with
  the halves on two threads at once). deki-esp32-integration registers it on
  the ESP32-P4.
- `QuadBlit::RegisterRectCopy`: a platform whose DMA copies memory faster than
  its CPU copies a large plain RGB565 copy as one rectangle. Over whole rows
  of the target it may go on while the CPU draws: a blit then waits only
  until the copy has passed the rows it touches, a pass writing on its own
  (`BeforeWriting`) for all of it, and the render system for the rest before
  the frame is shown (`QuadBlit::FinishCopies`). deki-esp32-integration
  registers it on the ESP32-P4, where it took the farm's map from 16 ms of
  CPU to 1.3.
- `IScanOrderedDisplay::SendsPartOfAStrip`: a display that sends only the
  part of a strip it is told, of any width, says so, and a strip that
  changed in part is drawn only there instead of across its whole rows. The
  default is no, as before. With two cores, such a frame's parts are played
  back on both, half their rows each (`QuadBlit::PlayRecording` takes the
  columns to draw), when that saves more than recording the frame costs
  (`SetRecordCostPixels`, 32768 pixels of drawing by default). What changes
  apart along such a strip (a picture at one end, a widget at the other) is
  drawn and sent as separate parts, up to four, rather than one across the
  space between; gaps cheaper to draw than a part are drawn with them.
  deki-display's DSI panels say yes.
- `IScanOrderedDisplay::EndStrips`: called once a frame's last strip has been
  sent, for a display that puts strips together into frames (deki-display's
  DSI panels). The default does nothing.
- Strips drawn on two cores, where the platform has one to spare
  (`RegisterParallelRows`; deki-esp32-integration registers it on the
  ESP32-P4): the frame is recorded once, walking the scene once, and each
  strip is drawn from the recording on both cores, half its rows each. A
  recording keeps every Blit, BlitScaled and BlitRuns into it and the
  frame's clear (`QuadBlit::BeginRecording`, `PlayRecording`); playing back
  uses no state of QuadBlit's shared between threads. Anything that writes
  the frame other than by blits (a pass writing into it itself, lighting)
  gives the recording up, and the frame is drawn as before, retried after
  120 frames. A frame redrawn in parts (`redrawChanges`) can be too, when
  asked (`SetTwoCoresForParts`, off by default: on the Elecrow 9" the second
  core playing such frames back, frame after frame while something moved,
  made the panel's brightness flicker, where one core drawing the same
  pixels did not), once its
  changed rows reach 12% of the screen's (`kTwoCoresFromRows`; below that,
  recording costs more than the second core saves): only the rows of each
  strip that changed are played back and sent, strips without changes not
  at all. Strips of columns and a kept or captured frame are drawn as
  before. The same pixels (checked against whole frames, strips of odd
  heights, rows down and up, in buffers of the renderer's or lent by the
  display). On the Elecrow 9" the farm in strips went from 41 to 52 fps; a
  smart home panel's scene changes, redrawn in parts, from 37.5 to 41.6 fps
  at worst.
- `QuadBlit::SetScaledCacheLimits`: a platform with memory to spare lets the
  scaled cache hold more than its 256 KB and 64 sizes.
  `RenderProfiler::AddPath` takes a count of blits (1 by default).
- A plain opaque RGB565 source at a whole-number scale takes a path of its
  own (`RepeatRows`): each pixel repeated across a row as stored, the row then
  copied down. The same pixels as before (checked against the pipeline at
  2x, 3x and 4x, clipped).

### Changed
- `minEngine` 0.50.0: uses what is new in engine 0.50.0, so an older editor keeps
  this package's previous version.
- `DeferredClear::runLit` is gone: the clear is never lit, so it always
  runs plain (`run`). A frame of only the clear is not lit, so nothing needs
  the lit clear any more.
- `QuadBlit::WatchWrites`: notes the next write into a buffer, by a blit or
  a pass that says so (`BeforeWriting`, `NoteWritten`).
- A strip drawn whole leaves its clear to the renderer, as a whole frame
  does: a pass that covers the strip takes it instead of drawing over it
  (a map's view copy then copies its rows as they are, not blended). The
  same pixels as before.
- Objects outside a strip are passed over in the frame's later strips
  outside their reach (outside the whole view, in all of them), instead of
  being looked at in every strip until the one they draw in. On an ESP32-P4
  strips of the farm went from about 1,550 objects looked at a frame to 950.
- In Auto, a display that offers strips (`RegisterScanOrderedDisplay`) gets
  them when its whole frame does not fit in internal RAM, whether or not it
  takes partial frames.

### Fixed
- **Lights changed the camera's clear colour.** The 2D light was laid over
  the whole frame, so the clear colour was lit with what was drawn on it: a
  sky of `#9CCBEA` under a sun and an ambient light adding up to 1.65 came
  out white, and in a scene of lit meshes the clear colour was all the 2D
  light fell on. `litUpToSortOrder` could not stop it. Now lights light what
  is drawn and never the clear colour, as in Unity and Godot: it shows as
  set wherever nothing covers it, and through what covers it in part (a soft
  edge, a translucent sprite) by as much as shows. What is drawn under the
  light goes into a layer of its own (the frame's size, 3 bytes a pixel, in
  external memory where there is some, kept while the scene has lights),
  which is lit and laid over the frame. A first draw that covers the whole
  view opaquely needs no layer and is drawn and lit as before, and so is a
  camera that does not clear. With no memory for the layer the log says so
  once and the clear colour is lit as before. On the GPU the frame's alpha
  keeps the two apart (`BlitSink::BeginLit`, `QuadBlit::BeginLitSinkFrame`).
  With nothing drawn under the light, no 2D light is laid at all. Not yet
  measured on a board: a lit 2D scene with no full-screen background pays a
  pass over what it draws to lay the layer.
- **The Render Profiler window opens.** It called ImGui without the
  context the editor hands a package, and faulted on its first frame.
- **Drawing in strips while redrawing only what changed left old pieces
  on a panel without tear-free sync.** A strip that changed in part was
  drawn only across the change, in a buffer every strip shares, but such
  a panel (deki-display's, on a PicoCalc for one) sends whole rows of what
  it is told: the rest of each row went out with what another strip had
  left there. A strip of rows that changed is now drawn across its whole
  width.
- 2D lighting builds where the C++ library has no threads (a Raspberry Pi
  Pico build): it lights the frame on one thread there.
- A copy the platform left running into a strip (`RegisterRectCopy`) is
  finished before the strip is sent.
- Redrawing only what changed: an object switched on or off redrew every
  object drawn after it, all over the screen, because each one's place in
  the draw order had moved by one. A renderer's place in the order no
  longer counts as a change by itself; one that drew before another last
  frame and after it now is drawn again whole, and objects that come or go
  redraw their own area, as before
  (`RedrawChanges.AnObjectSwitchedOnOrOffRedrawsOnlyItsArea`: 144 pixels
  sent where 592 were; `ABlockMovedInTheDrawOrderIsRedrawn`).

## 0.40.0

### Added
- **Pixel Grid on the camera: what Pixel Perfect snaps to.** `Screen`, the
  default, keeps the camera and everything drawn on whole screen pixels. On
  a screen that shows the art larger the camera then moves a screen pixel
  at a time: a 2:1 isometric walk at 2x moves the map 2 pixels across and
  1 down every frame, where it moved 2 down every other frame. `Art` is
  the grid Pixel Perfect had: the art's own pixels, so nothing sits between
  two of them. At 1x the two are the same. `FrameCamera::snapStep` is 1
  for `Screen`.
- **Blits onto ARGB8888 at a whole-number scale take a fast path.** Every
  fast path was for RGB565 screens, so on an ARGB8888 one every sprite and
  tile, even at 1:1, was sampled pixel by pixel by the generic pipeline.
  A plain blit (no tint, key, dither or flips) at 1x, 2x, 3x and so on now
  reads each source pixel once and fills the block it covers
  (`QuadBlit::WholeScaleRows_ARGB8888`), with the pipeline's pixels. Nothing
  to set. On the Anbernic RG40XX H (640x480, a pixel-art farm drawn at 2x)
  blits went from 12.3 to 6.4 ns a pixel and the game from 35-47 to 60
  frames a second.
- **A renderer can draw many pieces.** `RendererComponent::GetPieceCount`,
  `GetPiecePlace`, `GetPieceExtents`, `RenderPieceContent`, `GetPieceVersion`
  and `GetPieceDrawKey`: each piece is placed and sorted on its own, as a
  child object would be, and read from the one component. A renderer with no
  pieces (the default) draws as before. deki-2d's `SpriteBatchComponent` uses
  it.
- **Sprites are drawn from runs.** A sprite drawn 1:1 and unturned onto
  RGB565 keeps its box of non-transparent pixels as runs: for each row, how
  many pixels to pass over, how many to copy and how many to blend, with
  only those pixels kept (`QuadBlit::PackRuns`, `BlitRuns`, `PackedPixels`).
  Drawn from the picture, every pixel of an animation frame was read, three
  bytes each, to find the ones to draw; where pictures are in external
  memory that reading was most of what a character cost. A sprite mirrored
  across or down has runs of its own, and a tint or a fade is applied as the
  runs are drawn, so it can change every frame. Nothing to set: the runs are
  made the first time a sprite of up to 128x128 pixels is drawn, on targets
  that have external memory, in 64 KB blocks of it taken as they fill: up to
  eight, and never the last half megabyte the target has free. A
  character's frame takes about 1.2 KB. A sprite scaled, turned or
  dithered, or one there is no room for, is drawn as before, and another
  scene starts with the store empty. The pixels are the same, checked
  against the plain blit over random pictures, mirrors, tints, positions
  and clips, and on a board frame by frame. On a LilyGO T-Deck the "Your
  first game" farm with 16 villagers walking went from 18.6 to 16.7 ms a
  frame, the display's 60 fps, as with none; it holds 16.9 ms with each
  villager on a sheet of its own (256 frames, about 300 KB of runs), and 17
  ms with half of them mirrored, a quarter tinted and a quarter faded.- **The profiler breaks a frame down by object.** While it is on, each
  renderer, and each render pass on each object, has a row
  (`RenderProfiler::TakeObjects`): its path and type, its share of finding
  what changed, of making and of drawing its pixels, how many times it was
  drawn, and why its area was drawn again (new, changed, still on screen while
  the world scrolled, drawn over a pin). Off, nothing is counted. The
  **Render Profiler** window (Tools > Rendering) shows the rows for the Play
  view, or for a board on a serial port. Render passes name themselves for it
  (`RenderPass::Name`, "Render pass" unless they say otherwise).
- **Redraw Changes moves the last frame when the camera scrolls.** A camera
  that moved by whole pixels, and sits on whole pixels, used to redraw the
  whole frame; now the frame's pixels are moved and only the edge it uncovers
  and what changed besides are drawn. Frames match ones drawn whole. A scene
  with 2D lights, a frame drawn in strips, a camera between pixels, and a
  render pass that reports its own changes but not
  `RenderPass::FollowsScroll` still redraw whole frames.
  `DekiRenderer::ScrolledBy` and `RenderContext::scrollable`, `scrollX` and
  `scrollY` carry it; a custom renderer needs no change. New virtuals on
  `DekiRenderer` and `RenderPass`: packages built against the old headers
  must be rebuilt.
- **What stays on screen keeps its pixels while the camera scrolls.** A
  renderer drawn the same at the same place on screen, such as a HUD panel
  under the camera, keeps the pixels of its opaque middle as the frame moves
  (`DekiRenderer::ScrollPins`); only its see-through edge and the band it
  leaves are drawn again. Anything drawn over it that moved redraws it.
- **A drawing's area is only what it can write.** A sprite, shape or other
  renderer drawn 1:1 and unturned counts only the box of its non-transparent
  pixels as changed: an animation frame's empty margin is not redrawn.
  `QuadBlit::VisibleBounds` and `QuadBlit::OpaqueInterior` work them out;
  they are kept, by pixels and revision, in a small table in external
  memory. Pixels with no `Source::revision` are not trimmed.
- **Changed parts close together are drawn as one.** Each part redrawn walks
  the scene and sets up every render pass again, so parts are merged while a
  merge adds fewer pixels than that costs (`DirtyRegion::MergeCheaperThan`,
  `DekiRenderSystem::SetPartCostPixels`, 4096 by default).
- `DeferredClear::colour` and `QuadBlit::PendingClearColour`: the colour of
  a clear still pending, whatever it covers, for a render pass about to write
  every pixel the clear covers in a frame or a redrawn part of one, which then
  drops the clear (`DeferredClear::pixel` stays for whole frames only).
  `DekiRenderSystem` and the lit clear of 2D lights give it.
- `QuadBlit::SwapClipState` sets the clip stack, the target limit and the
  clip switch aside, for a pass drawing into a buffer of its own in the
  middle of a frame.
- **Finding what changed reuses what it measured.** A renderer can give a
  draw key (`RendererComponent::GetDrawKey`): a value from its own fields
  that changes whenever its content could. While the key, the object's scale
  and its turn stay the same, what was measured of its content (its size,
  pixels, area and the signature they make) is reused, and only where it is
  drawn is worked out again; a renderer with no key is measured in full each
  frame as before. Kept in a table in external memory. A new virtual on
  `RendererComponent`: packages built against the old headers must be
  rebuilt. On a LilyGO T-Deck, finding the changes of the "Your first game"
  farm went from 7.6 to 6.2 ms a frame.

### Changed
- `minEngine` 0.40.0: built against engine 0.40.0. A build of this package
  from before does not load and is rebuilt.
- **A frame redrawn in parts costs less with many sprites moving.** On a
  LilyGO T-Deck, the "Your first game" farm with the camera following the
  farmer and villagers walking about went from 18.1 to 16.6 ms a frame with 4
  villagers, 20.6 to 16.7 ms with 8 (both now the display's 60 fps) and 26.3
  to 18.6 ms with 16. The pixels are the same: checked on the board, each
  frame drawn in parts against the same frame drawn whole. What changed:
  - A sprite drawn 1:1 and unturned blits only its box of non-transparent
    pixels, as only that box already counted as its area. An animation
    frame's empty margin is no longer read.
  - What is known of a source's pixels (its visible box, its opaque
    interior) is kept in a few places for each source, not one: sources that
    shared a place pushed each other out every frame, and each time the
    pixels were walked again.
  - Each part passes over the objects outside it from a short list of their
    areas, made as the frame's plan is built, without reading the plan.
  - A renderer's content is kept beside what is reused of it from frame to
    frame, not copied into the plan for every object every frame.
  - `DirtyRegion` keeps the sum of its areas as rectangles are added, and
    merging looks again only at the pairs a merge changed. The pairs merged
    are the same (new tests compare them with comparing every pair again).
  - A scrolled frame's rows find the pins they cross only where a pin
    starts or ends.
- `DirtyRegion::Add` joins a rectangle to one already there when their
  bounding box is no larger than the two together: a sprite that moved a
  pixel is one rectangle, not two. Above the merge threshold the set is
  merged down to a quarter under it, not to it, so the next rectangles are
  added without merging again.
- Parts are drawn as one when closer than 2048 pixels of extra area
  (`kPartCostPixels`, was 4096): a part costs less than it did.
- Changed parts are rounded out to 4 pixels, not 8 (`kRedrawAlign`): fewer
  pixels are drawn again around a small sprite. A display rounds what it is
  sent for itself.
- The frame's plan and its lists are in external memory (`ExternalAllocator`)
  where the target has it. They came from the C library, which on a board
  put them, or the sizes they grew through, in internal RAM.- Redrawn parts cost less. Taking what stays on screen out of what changed
  allocates nothing (1.85 to 0.2 ms a frame on the T-Deck farm), and a part
  passes over an object outside it that has nothing else to draw before
  setting anything up for it.
- Finding what changed no longer allocates every frame. `DirtyRegion::Align`
  folded its rectangles back through a new list each time and threw the old
  one away, so the region grew its list again from nothing: five allocations
  a frame on a T-Deck. It keeps both lists now.

### Breaking
- **Positive rotation now draws counter-clockwise.** `QuadBlit` applied the
  angle in screen space, where Y runs down, so a sprite turned clockwise while
  its children, lights, 3D and physics turned counter-clockwise. A rotated
  sprite now turns the same way as the rest of the engine, and a child stays
  fixed to a rotated parent. A scene or script that set a rotation by eye
  needs the sign of that rotation flipped.
- **A turned sprite no longer moves by a pixel.** `QuadBlit` read each pixel
  of a rotated draw at its corner instead of its centre, so a sprite turned
  by a half turn or a quarter turn landed one pixel right of, or below, where
  it stands unturned. It now covers the same pixels, as Tiled and other
  editors draw it. Rotated sprites placed by eye may sit a pixel off.
- **A scaled sprite reads the source pixel under each drawn pixel's middle.**
  `QuadBlit::BlitScaled` read the one under its left or top edge. A sprite
  drawn at a whole multiple of its size looks the same; one shrunk, or grown
  by a fraction, shows some different edge pixels: a 6-pixel strip drawn 2
  wide now shows its second and fifth pixels, not its first and fourth.
  Exactly between two pixels it takes the first, so halving still takes every
  other pixel from the first. This matches turned sprites and Tiled. The cost
  is the same.

### Fixed
- The profiler's kinds of component kept no name for draws whose content
  was reused, so a board's `DEKI:PROFILE` listed them as "?": `AddBlit` takes
  the name too.

## 0.30.0

### Declares the capabilities it uses
- `package.json` has `"capabilityDefines": ["opengl"]` and
  `"filtersTexturesWith": ["opengl"]`: its GPU code tests
  `DEKI_CAPABILITY_OPENGL`, and its GL sprite sink draws textures filtered.
  The editor reads them instead of knowing `opengl` itself; needs the editor
  from this release.

### Changed
- `minEngine` 0.30.0: built against engine 0.30.0. A build of this package
  from before does not load and is rebuilt.
- **Lights are a feature** (`lights`, `DEKI_FEATURE_LIGHTS`, the Light
  component): a device build whose scenes and code have no Light leaves it
  out. Light.cpp is not compiled, nothing is lit, and the light loops stay in
  flash: such a game spends no internal RAM on lights (a T-Deck build had
  1.4 KB of their code there, and 4.2 KB of tables, below). Code that uses
  Light includes Light.h inside `#ifdef DEKI_FEATURE_LIGHTS`;
  `RenderingFeatures.h` turns it on in a build that does not configure
  features.
- The 2D light's colour tables (about 2 KB for each thread that lights) are
  allocated by the first frame lit, not held static: a game without lights
  keeps that internal RAM (4.2 KB on a T-Deck, where a second core lights
  too). With no memory for them the frame is drawn unlit, and the log says
  so once.
- The frame's clear waits for its first write, wherever that is: the
  renderer leaves it with QuadBlit (`SetPendingClear`), a blit into the
  buffer runs it first, and so must a render pass that writes into the buffer
  itself and says it does not (`RenderPass::WritesBuffer` false): it now
  calls `QuadBlit::BeforeWriting(ctx.buffer)` before it writes, as well as
  `NoteWritten` after. Such a pass that does not would have its pixels
  cleared over. Before, any pass with a hook had the clear made first.
- A frame holding nothing but its clear when the 2D light is due, and lit
  the same all over (`Lighting2D::Uniform`: no point or spot light in view),
  is cleared in the clear colour lit (`DeferredClear::runLit`) instead of
  cleared and lit after, still when the frame is first written. The same
  pixels. A 3D scene lit by an ambient light and the sun saves the 2D light's
  pass over the screen: 6.8 ms a frame on a T-Deck.
- A frame that cannot be drawn in strips (a 3D scene's) is drawn in a frame
  the display lends (`IScanOrderedDisplay::LendFrame`) when every pixel of
  it is drawn anew (the camera clears every frame, changes are not redrawn
  on their own, no screenshot is wanted), and goes to the display as it is.
  On a T-Deck that is the 5 ms copy of each frame gone: a 3D corridor of
  2,000 triangles at 19.5 frames a second, from 17.
- A render pass about to write every pixel of the frame itself can take the
  pending clear as one pixel (`QuadBlit::TakePendingClear`,
  `DeferredClear::pixel`), lit when the light came first, and draw it where
  it draws nothing: deki-3d's software rasteriser does, which saves the
  clear's own pass over the screen.
- The shader loader is registered once, as "Shader"
  (`ShaderAsset::kAssetTypeName`). Its second name, "ShaderAsset", was there
  because the reflection named an `AssetRef<ShaderAsset>` by its class; it no
  longer does (engine changelog).

### Added
- `GL::GenerateMipmap`, `gl::LINEAR_MIPMAP_LINEAR` and
  `gl::NEAREST_MIPMAP_NEAREST`, for filtered textures.
- A source's filter (`QuadBlit::Source::filter`: Point, Bilinear,
  Trilinear, the image's setting). `GLBlitSink` draws Bilinear blended
  between the four nearest texels, and Trilinear also between mipmaps by how
  small it is drawn, kept within each source so a frame or tile never takes
  in its neighbour's texels; a texture gets its mipmaps when a Trilinear
  source first draws from it. The CPU draws Point, as before.
- Lights: the `Light` component (Ambient, Directional, Point, Spot; colour,
  intensity, range, a spot's angle and softness, a sun's yaw and pitch, 2D
  bands, shadows). Every active Light in the scene lights deki-3d's meshes and
  the 2D world; a scene with none is lit as before, not at all.
- The 2D light, `Lighting2D`: worked out per 4x4 block, blended and dithered
  between blocks where it changes, up to twice a colour, laid over the frame
  by `Standard2DRenderer` before the first object above the camera's
  `litUpToSortOrder` (new; the default lights everything) or before a
  renderer that `LightsItself()` (new, on `RendererComponent`). Strips and
  redraws of part of the frame are lit as the whole frame, and a changed
  light is a changed region. On a device both cores light the pixels.
- On the GPU the 2D light is a full-screen pass, per pixel
  (`QuadBlit::BlitSink::Light`, `QuadBlit::LightSinkFrame`, the presenter's
  2D light program, HLSL in `editor/Light2DShader.cpp`, compiled into
  `GLLight2DShader.inl`). A sink that cannot light says so, once.
- In the editor: the Light inspector and its gizmos (a point's reach, a
  spot's cone), and a check of the scenes a build ships that lists each
  shadow-casting light a board without OpenGL draws without its shadows.
- OpenGL, where the platform provides `opengl` (its build then defines
  `DEKI_CAPABILITY_OPENGL`; a board never does and compiles none of it): the
  GL loader and shared context (`GLApi.h`), a presenter that builds each frame
  on the GPU (`GLPresenter`), the 2D drawn there too (`GLBlitSink`), and
  `ScreenEffect`, a full-screen shader over the finished frame. Types live in
  `DekiGL`.
- `ShaderAsset` (`.shader`): a GPU shader, written in HLSL. The editor
  compiles it (Slang, then SPIRV-Cross) to GLSL ES 3.00 and GLSL 3.30 for each
  use whose hooks it defines (`editor/ShaderUses.h`: deki-3d's meshes, screen
  effects), and the asset is that GLSL. Errors name the file and line, in the
  Console and in a build's problems; a build for a target without OpenGL that
  ships a scene using a shader stops. The editor lists it as the Shader asset
  type.
- A blit sink (`QuadBlit::BlitSink`), so a GPU that builds the frame
  (`GLPresenter`) can draw its 2D. While a sink frame is on
  (`QuadBlit::BeginSinkFrame`), every `Blit` and `BlitScaled` into that
  frame's buffer goes to the sink, worked out as the CPU would draw it
  (`SinkBlit`: the clipped rectangle and the 16.16 steps it samples with), and
  nothing reaches the buffer. Without a sink a blit tests one pointer more and
  nothing else changes.
- `DekiRenderSystem` draws the whole frames of a camera that clears into a
  sink that takes them: the clear is the sink's, and the buffer starts empty
  (transparent) and collects only what code writes into it directly.
  Redrawing only what changed is skipped then, as the sink's frame starts
  over each time. Strips and a camera that keeps its frame stay on the CPU.
- `RenderPass::WritesBuffer`: whether a pass writes into the buffer other than
  through QuadBlit. On a sink frame the renderer tells the sink after each
  hook of a pass that does (`QuadBlit::NoteWritten`), so what it wrote is
  composed in its place in the draw order. Yes by default; a pass that draws
  only through QuadBlit says no and saves a look through the buffer.
- `QuadBlit::Source::revision` and `QuadBlit::NextRevision()`: a number for a
  source's pixels, new whenever they are written, so a sink keeps its upload
  until it changes. `ForgetScaled` tells the sink too.

### Changed
- QuadBlit's row loops stay where they are meant to on an ESP32. Each one
  `Blit` or `BlitScaled` calls is in IRAM and never inlined into those
  callers, which run from flash; before, the compiler inlined some of them and
  dropped their IRAM copy, and which ones changed with any edit nearby (the
  1:1 alpha blend of RGB565A8 sprites ran from flash). The general per-pixel
  path (`BlitRows`) is in flash, as it was in every build: in IRAM it took
  12 KB and drew Wyrdmoor on a T-Deck no faster. IRAM on a T-Deck build:
  2.4 KB more.

## 0.22.0

### Changed
- The frame buffer and the render strip are counted in the engine's memory
  figures. They came from `Memory::AllocateInternal`, which counts nothing, so
  the largest buffer on a board was missing from every total and from the
  editor's Memory panel. They now come from `Memory::Allocate` in the Internal
  region, as before in internal RAM.
- `minEngine` 0.22.0: built against engine 0.22.0. A build of this package
  from before does not load and is rebuilt.

### Fixed
- A Linux desktop game no longer crashes as it exits. A package's render pass
  (deki-particles) was detached from a pass list that static destruction had
  already freed.

## 0.21.0

### Changed
- `minEngine` 0.21.0: built against engine 0.21.0. A build of this package
  from before does not load and is rebuilt.
- **Redraw only what changed** (project setting `redrawChanges`, off by
  default; `DekiRenderSystem::SetRedrawChanges`). Before drawing, the
  renderer compares each object with the last frame: where it lands and what
  decides its pixels (content and its version, size, pivot, tint, scale,
  rotation, clip, place in the draw order). Only the parts that differ are
  cleared, drawn and sent; a frame where nothing moved costs only the
  comparison. Past 75% of the screen, or when something cannot say what it
  draws, the frame is drawn whole as before. Whole frames and strips both do
  it, and a display that alternates buffers gets every change since each was
  drawn. On a T-Deck Plus the demo's menu went from 7.6 ms render and 3.4 ms
  send to 2.0 ms and 0.1 ms; a fully animated scene costs what it did. The
  editor's Play view does it too.
  - `DekiRenderer::FindChanges` and `RenderContext::redraw` (Standard2DRenderer
    implements them). `RendererComponent::GetContentVersion`: a component
    whose pixels change in place says so; one that does not counts as
    changed every frame it draws. `RenderPass::ReportsChanges`,
    `AddChanges` and `FinishChanges`: a pass that cannot say where it draws
    makes every frame whole, as does a pass with hooks other than Execute or
    a camera that does not clear.
  - `QuadBlit::SetTargetLimit`: a rect every blit stays inside, even with
    clipping off (`ignoreClip`), so nothing writes outside the part redrawn.
  - The profiler's `Changes` entry times the comparison.
  - **Packages built against an older deki-rendering must be rebuilt**:
    `RendererComponent` and `RenderPass` have new virtual functions.
- Drawing in strips keeps each object's content with its place in the
  frame's plan instead of in a map rebuilt every frame.
- **No clear under a full-screen background.** A whole frame was cleared to
  the camera's colour and then drawn over. `Standard2DRenderer` now clears
  just before its first draw, and not at all when that draw is opaque and
  covers the screen: 0.49 ms a frame on a T-Deck Plus. Passes can write
  anywhere, so the clear comes before any of them runs (an Execute pass only
  for an object it `WantsObject`). A renderer takes this on with
  `DekiRenderer::ClearsLazily()` and `RenderContext::clear`.
- **See-through sprite edges draw faster.** An untinted sprite with soft
  edges blended them through the general per-pixel pipeline; it now has its
  own loop, which also skips each row's transparent run without reading it.
  Its blits in the demo's meadow take 1.29 ms instead of 1.97 ms on a T-Deck
  Plus (render 5.9 to 5.1 ms), with the same pixels. Blends onto RGB565 mix
  red and blue in one word: two multiplies fewer a pixel, the same result.

- **Turned sprites draw faster.** A rotated blit visits only the pixels
  of its box that land inside the sprite, worked out once a row, instead of
  testing every pixel of the box. An RGB565 or RGB565A8 sprite turned onto
  an RGB565 frame, tinted or faded, has its own loop (`TintRotatedRows` in
  the profiler) instead of the per-pixel pipeline: the demo's spinning gear
  takes 0.67 ms instead of 0.87 ms on a T-Display S3, with the same pixels.
  Other rotated blits (a colour key, dithering, flips, other formats) run
  from flash, so they take no internal RAM.
- Scaled sprites and particles onto RGB565 find each source pixel with a
  shift instead of a multiply (`TintScaledRows`): 5% faster.

### Added
- `Fingerprint.h`: a 64-bit fingerprint over 32-bit words with 32-bit
  multiplies only, for telling whether something changed since the last
  frame. A 32-bit microcontroller has no 64-bit multiply.
- `QuadBlit::Source::stretchWidth` / `stretchHeight`: one column or one row
  drawn as the whole picture it stands for, placed, scaled, clipped and rotated
  as that picture would be. A plain opaque one onto RGB565 is filled row by row
  (`StretchRows` in the profiler) instead of sampled pixel by pixel.
  `QuadBlit::DrawnWidth` / `DrawnHeight` give the size a source is drawn as.

### Removed
- **Dirty-rect tracking** (project settings `dirtyTileTracking` and
  `dirtyTileSize`, `QuadBlit::MarkDirty`, `SetDirtyTracking`,
  `DekiRenderer::trackDirty`, `GetLastFrameDirty`). `redrawChanges` does the
  same job and also skips the drawing. A project's old keys are ignored; turn
  on `redrawChanges` instead.

## 0.20.0

### Added
- Strips along a display's refresh. A display that wants it offers
  `IScanOrderedDisplay` (`RegisterScanOrderedDisplay`): the order its panel
  refreshes the screen in, rows down or up, or columns left to right or
  right to left. `DekiRenderSystem` then cuts strips along it, in that order,
  and sends each with `PresentStrip`: the whole strip, what changed in it,
  and whether it is the frame's first. A strip of columns is as many pixels
  as `bandRows` rows would be, in whole eights of columns so the ordered
  dither's tile stays where the whole frame has it. `RenderContext` gains
  `viewLeft` and `viewWidth`, the x twins of `viewTop` and `viewHeight`, and
  `DrawsInStrips` means strips of rows or of columns. Every whole-frame
  feature works in either: dirty rectangles, a camera that does not clear,
  screenshots. `Deki::IDisplay` does not change, so no package is rebuilt for
  it.
- Big-endian RGB565 (`DEKI_RGB565_BIG_ENDIAN`, see `Deki::kRGB565BigEndian`):
  `DekiPixel::Load565`, `Store565`, `ToMemory565`, `FromMemory565` and
  `FileToMemory565` read and write 565 values in memory's byte order. The
  blitter, its tint tables and chroma keys, clears and `GetPixel` use them.
  Copies of whole pixels are unchanged. The golden tests run in both byte
  orders and give the same hashes.
- `RenderProfiler` times each of QuadBlit's paths (its fast loops and the
  generic scaled and rotated pipelines): blits, destination pixels and
  microseconds per frame (`AddPath`, `TakePaths`). Entries carry the
  component's short name, which a stripped build's registry cannot give.

### Changed
- `minEngine` 0.20.0: built against engine 0.20.0. A build of this package from before does not load and is rebuilt.
- On the ESP32's Xtensa cores an RGB565 pixel is read and written with one
  16-bit access, aligned or not (`DekiPixel::LoadU16` and `StoreU16`). The
  cores handle unaligned loads and stores in hardware; GCC assumes they
  fault, so the byte-by-byte read it replaced was four instructions. Other
  targets use `memcpy`.

### Removed
- `halfWidthFramebuffer` and `interlaced60hz` from the Rendering settings:
  neither was ever built, though their tooltips described them as if they
  were. A project that still has them in its settings loads as before; they
  are left out when it is saved.

## 0.19.0

### Changed
- `minEngine` 0.19.0: built against engine 0.19.0, whose component metadata records the package each class is in. A build of this package from before does not load and is rebuilt.

### Added
- Japanese, Simplified Chinese and Korean: `editor/lang/ja.json`, `zh.json`
  and `ko.json` translate the names, tooltips and enum values this
  package's components show in the Inspector.
- The package's editor text goes through the editor's translation (`Tr`), so
  it shows in the editor's language. Needs the editor release that adds
  `Localization.h`; raise `minEngine` to it when releasing.

## 0.18.2

### Added
- `RenderProfiler`: once enabled, the draws, content time, blit time and
  pixels per frame of each component type, and the frame's clear. The ESP32's
  `DEKI:PROFILE` console request reports it.

### Changed
- **Blits are several times faster on the ESP32.**
  - A pixel is read from RGB565 sources byte by byte. With `memcpy`, which
    GCC makes a function call on the ESP32's Xtensa when the pixel may be
    unaligned, every pixel cost a call.
  - A 1:1 sprite drawn onto RGB565 with a tint or alpha tint runs in one loop
    per row, with the tint worked out once for each of RGB565's channel
    values. It went through the per-pixel pipeline.
  - So does a sprite drawn onto RGB565A8 scaled or tinted: each particle into
    its emitter's composite. The demo's two fountains took 3.6 ms a frame
    on a LilyGO T-Deck, now 2.4 ms.

  The pixels are the same as before.

## 0.18.0

### Added
- The render system places Screen Anchor objects for its camera and screen
  before each frame, so a HUD stays in the screen's corners on any screen size.

### Changed
- `minEngine` 0.18.0. Reflection ABI 21: the package must be rebuilt.
- **Names follow the code style** (deki-engine/docs/codestyle): types, functions and enum values are PascalCase, constants kPascalCase, members m_PascalCase, locals and parameters camelCase. The code is formatted with clang-format 22.
- The functions the editor finds by name are PascalCase: DekiRenderingRegisterComponents, DekiRenderingGetAutoComponentCount, DekiRenderingEnsureRegistered and the rest. Built against engine ABI 21; a build of this package from before does not load and is rebuilt.
- Renamed: `kInterfaceID`, `kRendererTypeID`, and the QuadBlit row functions (`RGB565A8BlendRow`, `RGB565CopyRow`, ...).

### Removed
- The camera migration from `pixelsPerMeter`, `zoom` and `pixelSnap` to
  `orthoHeight` and `pixelPerfect`.
- The former names from before 0.16.0 (bare class names, and deki-gpio's
  `DekiEsp32::ESP32PinSetup`). A scene that old is upgraded with 0.17 first.

## 0.17.0

### Added
- `DekiRendering::CurrentDrawView()`: the view being drawn (its pixels per
  meter and size), set by the renderer around a frame, so a component that
  bakes pixels can bake them at the density they are drawn at.

### Changed
- `minEngine` 0.17.0. Reflection ABI 20: the package must be rebuilt.
- The per-format pixel reads and writes (`SrcKind`, `ReadSrcPixel`,
  `ReadDstPixel`, `WriteDstPixel`) moved from QuadBlit.cpp into the public
  `PixelFormat.h`, so deki-3d shares them. Output is unchanged.
- **The camera frames the world, on every screen.** `CameraComponent` shows
  `orthoHeight` meters top to bottom (Orthographic) or a vertical
  `fieldOfView` (Perspective); the width follows the screen. A bigger screen
  of the same shape shows the same world, drawn bigger. `pixelPerfect` scales
  by whole numbers and puts the camera and every draw position on the
  art-pixel grid.
- The camera has a `projection`: Orthographic, or Perspective with
  `fieldOfView`, `nearPlane` and `farPlane` (these moved here from deki-3d).
- Scenes convert on load. A 0.16 camera's `pixelsPerMeter` p shows
  `p / project pixels per meter` times as close; `orthoHeight` is the
  project's old Framebuffer height (in meters, `targetHeight / pixels per
  meter` for a 0.16 project) divided by that, so the picture is the same on a
  screen of the old shape. `pixelSnap`, or the old project's Pixel Perfect,
  becomes the camera's `pixelPerfect`.
- The camera's inspector says what it shows on the previewed screen, and its
  gizmo draws that.

### Fixed
- `QuadBlit::RegisterKernel`/`GetKernel` checked an unsigned id for being
  below zero, an always-false comparison that ESP-IDF 6's GCC 15 build rejects.

## 0.16.0

### Fixed
- `DekiRendering_InitSystem` and `DekiRendering_ShutdownSystem` stay at global
  scope, for the same reason as the equivalent pair in deki-input: a generated
  translation unit names them and cannot know a package's namespace.
  `DekiRendering_DetachPass` is a normal API and stays in the namespace.

### Changed
- **Moved into the `DekiRendering` namespace.** Every component was declared at global
  scope, which made its identity a bare class name — the name a scene file
  stores and the name the registry keys on — so two packages defining one name
  collided there with nothing to tell them apart. Each component carries
  `DEKI_FORMER_NAME` with the name it was saved under before, so existing
  scenes load unchanged and are written back qualified on the next save.
  Code naming these types needs the namespace: `using namespace DekiRendering;` or a
  qualified name.
- Enum properties are stored by name rather than by number, so appending to an
  enum or reordering one no longer changes what a saved scene means. Files
  written before this still read.
- `minEngine` 0.16.0. Reflection ABI 17: the package must be rebuilt.

## 0.15.0

### Changed
- The display format is a `Deki::ColorFormat` rather than an `int`.
- Blit sources are built from a named `PixelLayout` with factory functions per
  format instead of positional booleans; 49 call sites were migrated and the
  positional form is gone.
- A transferred pixel buffer is released through `Deki::Memory`, and sources
  borrow their pixels by default rather than taking ownership implicitly.

### Removed
- The `clip2d` warning, which no pass had provided for a long time.

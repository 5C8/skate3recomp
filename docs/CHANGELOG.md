# Release notes

## 1.1.1

New

- **S3Native mod menu:** the PS3 S3Native mod menu, ported. Turn it on under
  **Settings > Mods > S3Native mod menu** (off by default), then press
  **DPad Left + Right Stick click** in game. Like on PS3 it appears in the game's
  own controller dialog. It has Adjustables (ollie/jump height, flip speed, run
  speed and more), Toggleables (no fall damage, fly mode, walk in air, no peds
  and traffic, ...), Visual Mods (colours, brightness, field of view, no
  shadows, clean replays, ...), Animation Mods (trick and animation replacer),
  San Van teleports, save mods, hotkeys (a debug camera on DPad Right + Right
  Stick click), Party Play names, saved configs and in-game chat on
  the community server (**T**). Configs are stored in `<user data>/mod_menu`.
  Seven PS3 items are left out because their Xbox 360 addresses are not mapped
  yet: Spin Speed, Double Tricks, Head Shake Multiplier, Arms Height, Broken
  Skater, Mute Environment and NPC Size. The menu works on Windows and Linux.

Fixes

- **Linux audio crackle, dropouts and crash (#14):** the native memory copy
  added in 1.1.0 placed every copy into the console's physical memory range one
  page off on Linux (it used the Windows memory layout). This corrupted the XMA
  audio buffers: audio crackled, cut out, and the game then crashed in the audio
  decoder or the skateboard sound code. Windows was not affected.
- **Skater fading near the camera:** when the camera closes in, the faded
  skater is drawn as one even layer again, like the game does (a depth
  pre-pass), instead of showing the board and arms through the body.
- **Animation job crashes and freezes:** two guards on the game's animation job
  system. An animation command whose pose buffer lies past its pool is dropped
  instead of writing through a null pointer (crash) or hanging the job
  scheduler (freeze), and stale jobs still referenced in a job tree are skipped
  instead of crashing. Both log what they caught (`skate3_anim_cmd_guard`,
  `skate3_job_tree_guard`, on by default).

- **SDK revision:** `942046b66c098113fb578422f914b121e721f7c4` ([source](https://github.com/5C8/rexglue-skate3/commit/942046b66c098113fb578422f914b121e721f7c4)), unchanged from 1.1.0, used for both Linux and Windows builds.

## 1.1.0

Performance (most of it from the sk83_na_m milestone project, ported to retail).
Each piece of game code that now runs natively was checked against the retail
game's own function and gives byte-identical results.

- **Faster busy scenes:** the custom renderer no longer lets the game submit draw
  calls for static world geometry it already holds. Reflective windows and
  ad/photo billboards are included once their reflection or picture has been
  captured. Static items are built once and reused instead of every frame, and
  the world-shading pass records its meshes directly. At a busy Downtown test spot
  the game's own draw calls fell from about 650 to about 460 per frame.
- **Native game code:** the rigid-body physics solver (about 2.6x faster),
  animation pose and blend jobs, animation header decoding, collision queries,
  the job system's job runner, the audio library's lock and render-thread state
  setters and mesh submission. Audio updates run on their own thread, and the
  packed-animation fetch is split across helper threads.
- **Steadier frame timing:** the presentation clock from sk83_na_m. Frames are
  timed by when the game stored them, and the simulation tick timer runs on an
  exact 60 Hz line. In testing, the input-to-display delay went from 22-29 ms to
  about 19 ms, and frame-arrival jitter (99th percentile) from 9-15 ms to 3-4 ms.
  Also fixes the camera running a frame ahead after a respawn.
- **Profile-guided optimisation:** the Windows build is optimised with a new
  profile recorded on this code, and uses the mimalloc allocator.

Fixes

- **Game freeze:** fixed a race in the game's job system. A job could wait
  forever on a dependency that had already finished, freezing the game.
- **AMD GPU hang on Direct3D 12:** fixed. Shadow passes left shader inputs
  unbound, and render targets were created uninitialised, which hung AMD GPUs a
  few seconds into gameplay. GPU crash diagnostics (DRED) are now always on, and
  Direct3D 12 debug messages are written to the log.
- **Streaming stalls:** file lookups no longer hold the lock that every guest
  thread's atomic operations use.
- **Animation precision:** two-frame animation decoding now rounds exactly like
  the game.
- **Own skater proportions (Mods):** custom skaters' spine and legs are no
  longer displaced about a metre in cutscenes.
- **Executable icon:** the icon is now part of the repository
  (`resources/icon.ico`) and always built into `skate3.exe`.

Vulkan and Linux

- **Frame generation on Vulkan:** generated frames between game frames
  (**Settings**, off by default) now work on the Vulkan backend, including Linux.
  The FPS counter shows the real game rate next to the presented rate there too.
  The separate native render thread remains Direct3D 12-only.

Diagnostics

- Lua script errors, cutscene ground snapping and traffic-network loading are
  logged. A call through a null function pointer logs the guest call stack.
  New `skate3_character_load_trace` option (off by default).

- **SDK revision:** `942046b66c098113fb578422f914b121e721f7c4` ([source](https://github.com/5C8/rexglue-skate3/commit/942046b66c098113fb578422f914b121e721f7c4)), used for both Linux and Windows builds.

## 1.0.9

- **Linux:** Schedule GTK redraws on the UI thread to address the gameplay crash reported in [#7](https://github.com/5C8/skate3recomp/issues/7).
- **SDK revision:** `e948aee93a6e245d157ffd63ffa16d7fde03a145` ([source](https://github.com/5C8/rexglue-skate3/commit/e948aee93a6e245d157ffd63ffa16d7fde03a145)), used for both Linux and Windows builds.

## 1.0.8

- **Glass reflections:** reflective glass facades
  (`baseenvironmentreflective_simple`) now build their reflection normal like
  the game: on the mesh's stored tangent frame, without the base material's
  detail-map tilt and without clamping the normal map's z. Each pane now
  reflects the same part of the environment cube as in the original renderer.
- **World normals:** world materials now rebuild the vertex normal's z like
  the game's vertex shaders (`z = sign * sqrt(1 - min(x^2 + y^2, 0.999))`).
  The clamp gives X-facing facades a small per-UV-island tilt, which the
  glass reflections depend on.
- **Reflective paving:** `baseenvironmentreflective` (reflective paving) uses
  the mesh's stored tangent and the game's normalized tangent-space normal for
  its reflection, and the environment cube is sampled at the console's
  isotropic, nearest-mip level instead of an anisotropic one.
- **Reflection cube:** reflective materials take the cube the game binds for
  their draw instead of the material's `environment` channel.
- **Hair:** the create-a-skater (`cac_hair`) and default hair shaders follow
  the game's code. Hair is lit along the strand direction from the mesh's
  tangent; it used to fall back to a screen-space axis, which made hair flat
  and too bright. The default hair shader's key and rim colours were swapped,
  and its two specular highlights were missing. World shadow on hair is
  limited by the game's shadow floor.
- **Skaters in shadow:** clothing, skin and the board keep the fraction of
  sunlight the game keeps in building shadow (`g_CSMSelfBias.w` floor on the
  world shadow), instead of turning almost black.
- **Own skater proportions (Mods):** new **Settings > Mods** option. Custom
  skaters keep the bone lengths of their own models; retail skaters are
  unchanged. Off by default.
- **Custom songs:** the iPod song list can be extended or replaced with
  `data/audio/music/custom_songs.txt` (up to 99 songs). Without the file
  nothing changes.

## 1.0.7

- **Online web pages:** skate.Feed, leaderboards, team pages and the other
  EAWebKit pages now open on the community server. The pages are loaded from
  the host `skate3_web`, which has no real DNS entry; **Server Address** now
  points it at the server along with the other online hosts.
- **"Updating Reports" delay:** the Xbox 360 build sends its profile and
  AI-profile uploads to the fixed address `10.10.237.194`, which **Server
  Address** did not redirect. Each upload waited out 5-second connect timeouts
  and retries, so going online sat on "Updating Reports". That address now
  follows **Server Address** too.
- **Existing configs repaired at startup:** if a server address is already set,
  the game points every online host at it when it starts and saves
  `settings.toml`, so nothing has to be re-entered. Previously the repair only
  ran once the Settings menu had been opened.

## 1.0.6

- **Create-a-skater pictures:** the custom renderer now draws the skater
  pictures the game takes when you leave Edit a Skater. It follows the game's
  `PhotoEffects` pipeline: the 2D layers in front of and behind the skater
  (backdrop, team-profile frame, bars, logo and rotated gamertag), the pose the
  game sets for the picture, the picture's own lighting without world sun
  shadows, and the game's crop at any window aspect ratio.
- **Import Skater pictures:** skater pieces in the import screen's pictures
  are decoded before the picture is drawn, instead of streaming in over later
  frames and leaving only the background.
- **Neon and incandescent signs:** the game's `transparentincandescent`
  material (cinema neon, film-reel strip, marquee lettering, restaurant disc
  signs) now has its own shading path, ported from the game's shader. It uses
  each draw's live multiplier and exposure, keeps the sign's alpha, and follows
  the game's blend, culling and depth-write state per draw, so double-sided
  signs no longer show their mirrored back face through the front.
- **Waving flags:** `animated.flag` cloth now uses a port of the game's
  `vertexanimate_defaultVS/PS`. It uses the same per-vertex wind seeds and
  animation clock as the trees with the flag's own wave constants, draws both
  sides as the game does, and shows in the family colour key.
- **Settings text fields:** edits in text fields such as Server Address are
  now saved however you leave the field. Previously some ways of leaving it
  dropped the change.
## 1.0.5

- **Board stickers:** draw deck stickers in the custom renderer. The game
  renders them through a separate `character.shift` material that samples the
  graphic from its own texture with a dedicated UV transform. That texture and
  placement are now captured and composited in the character shader; the
  earlier `default_skateboard` decal path is removed.
- **Printed shirt logos:** draw printed garment graphics from the game's
  `cacstamp_cloth` stamp texture and placement, separately from the cloth dirt
  layer. ROPA stamp shaders use their own placement rows.
- **Custom team-logo tattoos:** match the game's tattoo blend, which uses the
  logo's alpha to blend its colour against neutral white before applying it to
  the skin. Transparent areas of custom logos no longer appear as a dark
  backing; opaque tattoos are unchanged.
- **Live Sign In:** add a Live Sign In checkbox to Settings > Online. It shows
  and changes the selected profile's `live_signed_in` value and applies on the
  next launch. A profile saved with this off signs in locally only, so the game
  reports that an Xbox LIVE sign-in is required and online play is unavailable.
  The row's reset action turns it on.
- **Animated tree leaves:** reproduce the game's `treeanimate_defaultVS`
  sway in the custom renderer. The renderer now uses the animated-tree
  vertices' wind seeds and the live shader constants, so these leaves move
  with the game's per-frame animation instead of remaining static. This is
  supported by both Direct3D 12 and Vulkan paths.

## 1.0.4

- **First-run setup:** remove the forced movie-completion override entirely,
  including the automation path. Confirmation input after choosing difficulty and
  camera could prematurely advance the movie state, leaving a broken difficulty
  screen instead of progressing. The game now controls its movie lifecycle.
  Existing `skate3_intro_movie_skip = true` configs cannot re-enable the unsafe
  override. Existing generated builds automatically have the old patch removed.
- **Profile sign-in during diagnostics:** the frontend logging probe preserves
  the selected profile. A logging-only run previously inherited automation's
  signed-out startup unless an additional flag was supplied.

The affected player confirmed that disabling the old movie-skip override allowed
setup to proceed. The successful log reaches gameplay and opens the save again.
Regression checks exercise the actual profile callback with normal/probe/automation
modes and verify that both existing and newly generated builds use the original
movie call, including when old configs enable the retired flag. No renderer
or save-file format changes are needed, and existing saves can be kept.

## 1.0.3

- **Custom-map cutout textures:** preserve diffuse alpha testing on tree,
  animated-tree and alpha-test materials when a specular/normal map is bound.
  These bindings previously suppressed cutouts, making some custom-map trees,
  fences and power lines appear solid. Explicit game alpha-test overrides and
  decal compositing retain their behavior.
- **Custom-map geometry:** accept vertex buffers with up to 15 trailing bytes
  of 16-byte allocation padding. San Vanelona uses these buffers extensively;
  the custom renderer previously rejected them when the allocation size was
  not an exact multiple of the vertex stride, leaving floors and walls missing.
  Only complete vertices are decoded.

Regression checks cover real San Vanelona buffer-size/index metadata, malformed
buffers, optional specular/normal bindings, game alpha-test overrides, and
character/decal exclusions. An additional local check exercised 969 validated
mesh records. All 15 Direct3D scene shader variants compiled, and all 106 Vulkan
variants were regenerated and their binding layouts checked. These are automated
and captured-data checks; final visual comparisons remain player testing.

## 1.0.2

- **Board shadows:** extend the custom renderer's board contact shadows to
  online players and ambient NPC skaters, supporting seven active skaters.
  Each board has its own placement and interpolation history. Skater identity
  checks prevent stale shadows when a skater disappears or a slot is reused.
- **First-run difficulty menu:** keep the menu's initialization drawing steps
  active while presenting it with the custom renderer. This addresses the
  startup path implicated in reports of missing choices and the Continue bar
  that appeared after briefly switching to the emulated renderer.
- **Fullscreen settings:** defer window resizing until the current settings
  frame has finished drawing. This avoids replacing graphics buffers while
  they are still in use. Both the Fullscreen toggle and Reset use this path.

Board shadows were verified in-game. Automated capture/identity and GPU-packing
checks cover multiple skaters, reused slots and inactive shadows. The difficulty
screen was checked with a fresh local profile; confirmation on the originally
affected remote PC remains pending. The fullscreen regression check reproduces
the old unsafe behavior and passes with the deferred callback, including rapid
toggles and a window closing before the change is applied; in-game verification
of that change is left to player testing.

The complete Windows download retains automatic bundled Title Update 3 setup,
the custom renderer enabled by default, profiles, online play, split screen,
enhanced fonts and SteamVR. Original game files are still supplied by the player.

Community Blaze server: **129.151.200.180**, configured under
**Settings → Online → Server Address**.

## 1.0.1

Automatic installation of the two verified bundled TU3 patch payloads after
retail ISO extraction. Already updated and mixed game folders are recognized,
and the runtime avoids applying an update twice.

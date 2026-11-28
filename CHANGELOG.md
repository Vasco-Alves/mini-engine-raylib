# Changelog

All notable changes to this project will be documented in this file.

## [Unreleased]

### Added
- **Path Inspector** (Render mode): pick a pixel of the path-traced image and see one of its paths drawn over the view: the camera ray, each bounce (orange diffuse, blue specular, green through glass) and the shadow rays toward the lights (yellow when they reach the light, red when blocked). A panel, docked next to the Raytracer Settings, lists every vertex: the surface the ray landed on, the path's weight on arrival, the light added there and what that adds to the pixel, each light sample with its shadow ray, how the path went on (the lobe, its chance and density, the bounce weight) and why it stopped (the sky, an emitter, the Russian roulette, Max Bounces). The CPU tracer re-traces the path every frame, so it follows edits and settings, and the samples of a pixel can be stepped through to see different random paths. The first piece of the tool's new direction: a lab for learning how a path tracer makes an image.
- **`RaytracerSystem::inspect_pixel`** (the inspector's tracing, with a `PathRecord` per path), **`prepare_cpu_scene`** (the CPU tracer's scene without a GPU) and **`me::systems::transform_update(Registry&)`**, for headless use; a `path_record` CTest test checks that every recorded path adds up to its sample, lands where it should and samples the lights.
- **Debug views** (Render mode, Raytracer Settings > View): besides the image, the viewport can show what the path tracer works with and how hard it works. *Normals* shows which way each surface faces as a colour; *Albedo*, each surface's base colour without light; *BVH Cost*, how many BVH nodes and shapes each camera ray tests to find what it hits, on a heat scale (a simple shape costs 3-10 tests, a detailed model 25-60, and the BVH's boxes show through); *Bounces*, how many times each pixel's paths bounce before they end. Each view explains itself under the selector, a key in the viewport's corner reads its colours, and the mouse shows the numbers behind any pixel (the normal, the colour, the nodes and shapes tested, the mean bounces). Both backends render them and agree (the BVH costs match exactly). On the GPU they come from two more builds of the compute shader, compiled the first time one of their views is shown, so the image's kernel is unchanged: same speed, same pixels. The camera ray's views compile in a fraction of a second; the Bounces build, the whole path tracer, takes several seconds the first time, before the driver caches it, and a toast says so before the window freezes.
- **`render_bench --view normals|albedo|cost|bounces`** renders the debug views headlessly; **`RaytracerSystem::probe_pixel`** returns what they show at a pixel, and **`BVH::traverse`** can count its work (`BvhCost`). A `debug_views` CTest test checks the heat scale, that counting changes nothing a query finds, that the BVH spares the camera rays most of a scene (0.9 shapes tested per ray of 51 in its scene) and what the views see and count, including that the Bounces view agrees with the path inspector.

### Changed
- **The path tracer shades opaque surfaces with a GGX microfacet BRDF**, sampled by importance, on both backends. Roughness blended a mirror direction into a diffuse one, a model whose directions have no probability density to weigh them by (which multiple importance sampling, next on the roadmap, needs) and whose look matched nothing physical: a smooth white plastic reflected like chrome, direct light only reached the diffuse part (no highlights; metals and mirrors got none at all), and a roughness of 0.5 halved a surface's diffuse light. Surfaces now follow the usual metallic-roughness model, the one the real-time viewport already used: GGX specular reflection with Smith masking and Schlick's Fresnel term (4% at normal incidence for non-metals, the base colour for metals) over a Lambert lobe for the light the specular lobe doesn't reflect, with the GGX width the square of the roughness. That split uses the specular lobe's directional albedo, read from a table of the lobe's own albedo over view angle and roughness (the GPU samples it as a texture), not the Fresnel term at the view angle: that term tends to 1 seen edge-on at any roughness, and rough surfaces then turned black at grazing angles, such as the far ground the spheres reflect along the horizon. Bounce rays sample the specular lobe through GGX's visible normals (Heitz 2018) or the diffuse lobe by the cosine, each about as often as it reflects light. Next event estimation weighs every light sample by the full BRDF, so lights now show specular highlights; point and directional lights, which no ray can hit, are reflected through a lobe at least as wide as a roughness of 0.2, and emitters seen in a sharper lobe come from the bounce ray instead. Smooth non-metals look like plastic now, not mirrors, and rough ones are a little brighter. Timed with `render_bench` against the old model, alternating builds: on the GPU the Cornell box is 5% slower, 600 spheres 6% slower and the demo scene 1.45x slower (its metals now trace shadow rays toward the lights); on the CPU the demo is 1.26x slower and the others within 7%. Both backends converge to the same image (the same error against a reference). In the Lite preset (no GI), surfaces still reflect along the mirror direction only, now fading out with roughness as before.
- **Rough metals keep their brightness**: single-scattering GGX loses the light that bounces between microfacets more than once, up to 70% of it for a white metal at roughness 1, so rough metals came out dark. The specular lobe is now scaled by 1 + F0 (1 - E) / E (Turquin 2019), E being the albedo of a white lobe from the same table, and a white surface reflects all the light it receives at any roughness and angle (the `brdf` test checks it). In the demo the roughest metal sphere goes from dark to satin blue; renders take 1-4% longer.
- **The demo's roughness lineup is metal**: with the GGX model a smooth plastic reflects about 4% of the light seen head-on, so the three blue spheres meant to show how roughness blurs a reflection hardly showed one (the old model made the smoothest a silver mirror). They are blue metal now: a mirror, a blurred reflection and a satin finish. New projects start from this scene.
- **Faster GPU path tracing**: the BVH walk descends along the nearer child in an inner loop instead of pushing it and popping it straight back (one node load and box test fewer per level), and mirrors and metals no longer trace shadow rays for a direct-light term this shading model multiplies by zero. Timed with `render_bench` on the laptop RTX 4070, alternating old and new builds: the demo scene at 960x540 goes from 49.1 to 33.6 ms per sample (1.46x), a field of 600 spheres from 91.3 to 74.7 (1.22x), a Cornell box at 512x512 from 15.8 to 14.2 (1.11x). The traversal visits the same nodes in the same order, so images are identical; the skipped shadow rays only change which random numbers later bounces draw (the error against an independent reference is unchanged).
- **Faster CPU path tracing** (about 3x): the BVH kept only each primitive's entity and box, so every ray test looked the entity's transform, shape, model and material up in the registry again, inverted its matrix (cubes, models, ellipsoids) and converted its colour to linear space, and every shading point did the same for each light. The BVH build now stores what a test needs (the world matrix and its inverse, a sphere's centre and radius, a plane's normal, the model's triangle BVH, the material in linear space), and shading reads the flattened light lists the GPU uses. Shadow rays stop at the first opaque surface they meet instead of looking for the nearest one (only a ray that crosses glass walks surface by surface), the box test no longer builds an `std::initializer_list` for its min and max, a model's triangle walk is pruned by the best hit so far, and mirrors and metals skip the direct-light term, as on the GPU. Timed with `render_bench --backend cpu`, alternating old and new builds: the demo scene at 480x270 goes from 31.8 to 10.7 ms per sample (2.97x), a Cornell box at 256x256 from 26.1 to 9.1 (2.88x), 600 spheres from 87.6 to 20.3 (4.32x). Images are identical except where the skipped direct light changes which random numbers later bounces draw (the error against an independent reference is unchanged). Like the GPU, the CPU tracer now renders the scene as it was at the last rebuild (every edit in Render mode) rather than reading components mid-render.
- **Instanced drawing and frustum culling in the real-time viewport** (4-17x faster with many objects, on top of the unit meshes below): objects are drawn instanced, one draw call per mesh however many objects use it (the unit cube, sphere and plane, and each mesh of each model), with each object's world matrix and material in a per-instance buffer uploaded once per pass; before, every object cost a draw call and a handful of uniform uploads, in the shadow pass and again in the main one. Objects outside the camera's view, or outside the sun's shadow volume for the shadow pass, are skipped first. At 1280x720 with shadows, timed with `render_bench --rasterizer`, alternating old and new builds: 600 spheres go from 3.0 to 0.75 ms per frame (4x), 2000 spheres and cubes seen from above, all in view, from 9.4 to 0.7-1.0 (about 10x), and the same 2000 from ground level, where part of them is out of view, from 8.8 to 0.5-0.7 (13-17x). Images match the old renderer's apart from a few pixels on silhouette edges (positions are now transformed on the GPU in another order). The lighting shader takes its material per instance, so it no longer serves raylib's own model drawing, and the shadow pass has a positions-only shader (`depth.vs`/`depth.fs`) of its own.
- **Model geometry stays on the GPU**: every rebuild (each frame something moves in RT Play, each edit in Render mode) copied every model's BVH and triangles into the GPU arrays and uploaded them again, once per entity using the model. They now live in their own buffers, uploaded once per model while the set of models in the scene doesn't change; a rebuild redoes only the top-level BVH and the per-entity arrays. On the demo scene a rebuild drops from 2.1 to 0.03 ms, and entities sharing a model share one copy of it.
- **The editor idles when there is nothing to draw**: Render mode runs uncapped only while samples accumulate (once the preview has them all it drops to the monitor's refresh rate instead of redrawing a finished image as fast as it can); Render mode and RT Play no longer rasterize the scene and its shadow map under the path-traced view; the Content Browser reads its folder on navigation, after its own changes and imports, and once a second, instead of every frame.
- **Reparenting keeps an entity where it is**: dropping it onto a new parent (or unparenting it) kept only its position, so under a rotated or scaled parent it turned and changed size. Its local position, rotation and scale are now recomputed against the new parent; Undo also puts it back in its old place among its siblings.
- **Undoing a delete puts entities back in their place**: a restored child went to the end of its parent's children; it now returns to its old position, and entities deleted together (a parent with its child, say) come back linked to each other.
- **Clicking a Hierarchy row's arrow** only folds or unfolds it; it used to select the row too.
- **Russian roulette follows the standard formula** (Arvo & Kirk 1990, as in PBRT and Mitsuba): a path continues with probability equal to the largest channel of its throughput, from the fourth hit on, after that hit's direct light. It used the albedo of the surface just hit (as smallpt does), from the third hit, and the GPU applied it before the direct light, so the two backends ran different estimators. Both choices are unbiased and the converged images are unchanged, but the albedo ignores the path's history and how much the surface actually reflects: a dark glossy floor reflects about 95% of the light, yet its paths continued 10% of the time with a weight of 10. Measured at 512x512 and 256 samples against references rendered with an independent seed, the noise at equal samples drops by 6% on a Cornell box, 16% on the demo scene and 20% on a Cornell box with a dark glossy floor, at the same speed; efficiency (1 / error squared x render time) improves by 25%, 41% and 54%. Starting the roulette at the second hit instead cut too early and was worse than before on the demo scene. (The figures first published with this change, 20%, 13% and 22%, compared images whose random numbers overlapped the reference's, which favoured the old formula.)
- **Editor look and feel**: a full theme instead of ImGui's defaults half-overridden — a neutral grey ramp with one violet accent, success/danger/warning colors for state changes, and no leftover default-blue fields, tabs or docking previews. Text uses Roboto instead of the 13 px bitmap font, with Font Awesome icons merged in (the icon font already shipped with rlImGui but was unused). Buttons come in kinds, so the action a screen is about stands out: *Create Project*, *Render*, *Export Image* and *Add Component* are primary; *Play* is green and *Stop* red.
- **Toolbar**: a fixed bar under the menu instead of a docked window, which also removes the empty tab strip it left above the panels. Icon buttons with tooltips and shortcuts for the transform tools; *Play* and *Render* centered, with Play's renderer (rasterizer or path tracer) in a dropdown instead of a bare "RT" checkbox; in Render mode the bar shows the sample progress and an *Export Image* button; a badge on the right names the mode.
- **Inspector**: labels in a left column and values in the right one, color-tabbed X/Y/Z fields, neutral section headers with an icon and a trash button instead of the red X, the entity's type icon next to its name, and model and sound slots that show the assigned file (a model used to read "Drag .obj / .glb Here" even when one was loaded). *Add Component* lists every component with icons, under Rendering, Physics and Audio, greying out the ones already present.
- **Project Hub**: a single card with the logo, version and tagline. Creating a project takes a name: the folder it goes in is remembered (or taken from the most recent project), shown as the target path with a *Change...* link, and asked for on the first *Create* if there is none. *Open...* sits with the recent projects, where folders that are gone show a *Missing* badge and any entry can be removed from the list (the x on hover, or right-click).
- **Raytracer Settings** grouped into collapsible sections (Sampling, Features, Environment, Camera & Lens) with tooltips on every setting, and the export dialogs laid out the same way, with resolution presets (HD, Full HD, QHD, 4K).
- **Content Browser**: icons per asset type instead of `[DIR]`/`[SCN]` tags, folders listed first and alphabetically, a clickable path, and folders open on double-click like everything else (one click selects).
- **Window title**: "scene * - project - Mini Engine". The engine rewrote it every frame with an FPS counter, hiding the editor's scene name and unsaved marker; `AppConfig::fps_in_title` turns that off (the game runtime keeps it).
- **UI scale** now uses ImGui 1.92's `style.FontScaleMain`; `io.FontGlobalScale` is obsolete there.
- **Real-time viewport 7-14x faster with many primitives**: cubes, spheres and planes are drawn from unit meshes uploaded to the GPU once, instead of raylib's immediate-mode `DrawCube`/`DrawSphere`, which regenerated every vertex (a 16x16 sphere is over 8000 sin/cos calls), transformed it on the CPU, and did so in both the shadow and the main pass, flushing the batch before each object. At 1280x720 the 500-sphere stress scene drops from 28.2 to 2.5 ms per frame and the 1000-sphere one from 67 to 4.9; the cost per object falls from about 68 to 5 us. Images are unchanged apart from tessellation: the sphere mesh is 32x32, since at 16x16 its silhouette shows facets, and the extra vertices cost nothing measurable.

### Fixed
- **The Lite preset was not noise-free**: the Russian roulette kept drawing random numbers on chains of mirror reflections, so mirrors and metals stayed grainy. With GI off the roulette is now off, and opaque scenes render noise-free in Lite. Glass still picks reflection or refraction at random on each hit, as it always did (the Lite button's tooltip and the documentation said sharp glass was noise-free too).
- **The CPU path tracer lit rough glass**: glass with a roughness above zero received direct and ambient light on the CPU, which the GPU never gave it.
- **`render_bench` could time the CPU as the GPU**: when `raytracer.comp` fails to build, the path tracer renders on the CPU whatever backend is selected, and the tool still reported the result as GPU timings. It now stops with an error instead.
- **No memory barrier between path tracer dispatches**: each GPU sample reads the running sum the previous one wrote, the UI samples the output as a texture and exports read it back, but nothing ordered those after the compute shader's image writes, which the GL spec leaves undefined (it merely happened to work on NVIDIA). A `glMemoryBarrier` now follows every sample.
- **Child spheres and planes in the path tracer**: their bounding boxes and the CPU hit tests used the entity's local position, rotation and scale, so a sphere or plane under a moved or scaled parent was clipped on the GPU and drawn in the wrong place on the CPU. Both now use the world matrix; spheres under uneven scale are ellipsoids on both backends. Point lights likewise use their world position in both path tracer backends and the rasterizer, so a child light follows its parent.
- **Random streams shared between pixels**: seeds were `pixel + sample x 719393`, so in images over 719,393 pixels (a 1080p export) a pixel replayed another's random numbers one sample later. Seeds now hash the sample number. No effect could be measured (the noise correlation of those pixel pairs was -0.001 before and +0.001 after), so this is hygiene.
- **The compute program was deleted twice**: stopping the path tracer deleted it without clearing its id, and the destructor stopped it again, by then possibly deleting another program or calling GL with no context. The lazy BVH build in `on_update` also built the GPU buffers without uploading them.
- **The CPU path tracer traced one bounce fewer than the GPU** for the same *Max Bounces*: it stopped at `depth >= max_bounces`, while the GPU loop shades hits up to `bounce <= max_bounces`, so CPU renders came out darker. Both now shade the camera hit plus N bounces; at 64 samples the two backends now give the same error against a reference and the same mean brightness.
- **Ctrl+P in Render mode** ran Play's stop, which reloads a Play snapshot that doesn't exist there and left the path tracer running. It now leaves Render mode, like *Stop Render*.
- **Undo for Freeze Rotation**: the X/Y/Z checkboxes were tracked as one widget, so toggling X or Y recorded no undo step. Each one now records its own.
- **Double-clicking an animation sidecar** (`*.anim.json`) in the Content Browser tried to open it as a scene.
- **Wireframe primitives took their color from draw order**: lines carry no normals, so through the lighting shader they used whatever normal the previous immediate-mode draw had left behind, and could turn grey depending on what was drawn before them. They are now drawn unlit, in their flat color.
- **Holding Ctrl+P toggled Play twice**: the shortcut used ImGui's key repeat, so a press held past 0.275 s started Play and stopped it again (and a held Ctrl+S saved repeatedly). Ctrl+P, Ctrl+S, Ctrl+Shift+S and Ctrl+N now act once per press; undo, redo and duplicate still repeat.
- **The Hierarchy's context menu could read freed memory**: *Duplicate* and *Create Empty Child* add a Transform, which can move the component storage the row kept reading afterwards (first when a scene passes 100 entities).
- **A failed scene save looked like a success**: the editor ignored the writer's result, so the scene was marked saved, *Save As* switched to a file that was never written, and answering *Save* to an unsaved-changes prompt went on to quit or open another scene, losing the changes. A failed write now leaves the scene unsaved under its old name and cancels the pending action.
- **PNG exports reported success when the file couldn't be written**: `RaytracerSystem::export_to_png` ignored `ExportImage`'s result. It now returns it and logs the failure, and an animation render stops at the first frame it can't save instead of rendering the rest. A game export likewise reports a `game_config.json` it couldn't write.

### Added
- **BRDF test** (`brdf`, CTest): checks the GGX sampler's weights against the evaluated BRDF and its probability density, that sampling and plain uniform integration agree on the reflected energy, that the specular albedo table matches the lobe it stands for, that a white surface reflects all the light it receives and no more (a white furnace test), and that grazing and extreme inputs stay finite.
- **`specular_albedo_lut`** (dev tool): regenerates the path tracer's specular albedo table in `raytracing_math.cpp` from the GGX lobe itself; run it after changing the BRDF or its sampling.
- **`render_bench --play N`**: times N RT Play frames (`render_realtime_frame`, as Play with the path tracer and the game runtime render them) of `--samples` samples each.
- **`RaytracerSystem::gpu_ready()`**: whether the GPU backend can render (its compute shader built).
- **`render_bench --rebuilds N`**: times the BVH rebuild, flatten and upload that RT Play repeats each frame something moves.
- **Multi-selection**: Ctrl+click adds an entity to the selection or removes it (in the Hierarchy or the viewport), Shift+click in the Hierarchy selects a range, and Ctrl+A (or *Edit > Select All*) selects everything. Delete, Duplicate, Unparent, dragging onto a new parent and moving, rotating or scaling with the gizmo act on every selected entity as one undo step; the gizmo sits on the active entity (the last one clicked) and the others turn and scale around it. The Inspector shows the active entity with a count of the others, and the status bar the count.
- **Selection outlines in the viewport**: corner brackets on each selected entity's oriented bounds, brighter on the active one. Until now only the gizmo showed what was selected, and nothing did with the select tool (Q).
- **Copy and paste components**: each component's **⋮** button (or a right-click on its header) has *Copy* and *Paste Values*, which pastes onto every selected entity, adding the component where it's missing; *Add Component* offers a copied component to the entities that lack it. Transform pastes position, rotation and scale and keeps the hierarchy.
- **Lights and cameras from the Hierarchy's + menu**: *Point Light*, *Directional Light* and *Camera*, next to the empty entity and the primitives. New entities appear where the editor view meets the ground instead of at the world origin, which may be off-screen; a camera is created at the current view, looking where it looks, and is active only if the scene has no active camera yet. Each is one undo step.
- **Drag assets from the Content Browser into the viewport**: a model (.glb, .obj) lands on the surface under the mouse, found with the path tracer's BVH, or on the ground plane over empty space; a Lua script attaches to the object under the mouse. Double-clicking a model adds it where the view looks. All of it is undoable and selects the result, and the Content Browser's tooltips say what each kind of file does when dragged or double-clicked.
- **Notifications** in the bottom-right corner when a scene, layout, render, animation or game export is saved, when a script is attached, and for every warning and error logged (the first line; details stay in the Console). A burst of messages, such as a script failing every frame, updates one notice with a count instead of stacking.
- **`HitPayload::entity`**: the entity a path tracer ray hit.
- **Status bar**: open scene and unsaved marker, the selection, entity count and frame time (path tracer resolution and backend in Render mode).
- **Scene Hierarchy search and a + button** for creating entities, which was only reachable by right-clicking empty space; each row shows an icon for what the entity is (camera, light, model, primitive, sound, script).
- **Console filters**: info/warning/error toggles with counts, a text filter, and icons per level. Engine messages are no longer all green.
- **Confirmation before deleting files** from the Content Browser: it removes them from disk.
- **`me::assets::model_uri`**: the path a model was loaded from, for display.
- **`render_bench --seed N`** (and `RaytracerSystem::seed_salt`): salts the random streams. Renders with different seeds are independent; with the same seed they reuse the same random numbers sample for sample, so an image compared against a reference rendered with the same seed looks less noisy than it is.
- **`render_bench --frames N`**: with `--rasterizer`, times N frames after a short warm-up and reports ms per frame and fps, with a readback so the GPU work is included. A single frame measured mostly driver setup.

## [1.1.1] - 2026-09-30

A usability pass driven by a step-by-step comparison of the render workflow against Blender: common operations take fewer actions, and the render preview now converges on its own.

### Added
- **Quick primitive creation**: right-clicking empty space in the Scene Hierarchy now offers Cube, Sphere and Plane under *3D Primitive*, next to *Create Empty Entity*. Each is created with its shape attached, selected, and undoable in one step — previously it took an empty entity, *Add Component* and picking the shape type.
- **BVH benchmark** (`bvh_bench`, dev tool): times the path tracer's triangle and object BVHs against an exhaustive search over the same primitives — build time, tree depth and time per ray — and checks that both find the same hits. It reports timings, so it stays out of CTest; run the Release build.
- **Render benchmark** (`render_bench`, dev tool): renders a scene file headlessly through the path tracer — the same settings, accumulation loop and PNG writer as *Export to PNG*, from the editor's default camera — and reports the time per sample on the CPU or GPU backend. Used for reproducible figures and backend comparisons; out of CTest, like `bvh_bench`.
- **Build and test presets**: `cmake --build --preset <name>` and `ctest --preset <name>` now exist for every configure preset, as the README already documented.

### Changed
- **The render preview accumulates by default** and restarts whenever the camera moves: a still view converges to the preview sample count, and navigating starts over instead of smearing samples from the old viewpoint. A camera move does not rebuild the BVH. *Accumulate Data* still switches to the live, noisy preview.
- **Single click to type into numeric fields** (ImGui `ConfigDragClickToInputText`): a plain click starts text entry, as in Blender; dragging still scrubs the value.
- **Three-quarter default editor camera**: the viewport opens looking at the origin from a 45° angle, like Blender's default camera, instead of straight from the front. Its rotation now matches its initial target, so the view no longer jumps when flying starts.
- **New scenes place the cube exactly at the origin** (it was at y = 0.05).
- **Faster GPU path tracing, now traversing like the CPU**: the compute shader pushed both BVH children unordered, traced shadow rays past the light, and inverted a 4×4 matrix on every sphere, plane, cube and model hit to recover the world distance. It now visits the nearer child first, bounds each model's triangle BVH by the closest hit so far and each shadow ray by the light's distance, and converts local hit distances with the transform's scale — as the CPU backend does. Same images; at 1920×1080 and 8 bounces the demo scene drops from 473 to 199 ms per sample, the Cornell box from 181 to 146.
- **Demo assets with a known origin**: the jump sound is now synthesized by `tools/make_jump_sound.py` (mono, 0.32 s) instead of a downloaded effect whose source was not recorded, and the README credits the Stanford Dragon and states its terms.
- **The version is defined once**: `version.hpp` is generated from the root `project(VERSION ...)`, so the editor's About text and the release archive name always agree.

### Fixed
- **Renders took one sample fewer than requested**: the raytracer's counter holds the index of the next sample, one ahead of the samples in the image, and the export, the animation render and the viewport target compared against it — *Samples = N* accumulated N − 1, and the minimum export of 2 was really 1. They now stop at exactly N, the progress counters show the samples taken, and 1-sample exports are allowed. RT Play's internal +1 workaround is gone.
- **Indirect light came out half as bright as it should**: a diffuse bounce was multiplied by the surface albedo *and* by an unexplained 0.5, while the direct term used the albedo alone. Cosine-weighted sampling already cancels the BRDF's 1/π and the cosine term, so the bounce weight is the albedo: the extra factor darkened every indirectly lit surface, and halved again with each further bounce. Both backends now carry the full albedo, so bounced light, colour bleeding and the light reaching surfaces that never see a lamp are brighter (bright scenes may want a lower Exposure than the 0.6 default).
- **GPU accumulation drifted from the CPU and stalled**: the compute shader kept its running average in the 8-bit output image, after tonemapping. Averaging tonemapped values darkened noisy, indirectly lit regions (the curve is non-linear), and once a new sample moved the average by less than half an 8-bit step — after a few hundred samples — the image stopped refining. The GPU now sums linear radiance in an RGBA32F image and tonemaps the average, like the CPU path, which now also rounds to the nearest 8-bit value as the GPU store does: the two backends agree to within rounding.
- **Linux archives were several times larger than the Windows ones**: ELF binaries keep their symbol table inline, while MSVC writes symbols to separate `.pdb` files that are never installed. CPack now strips the packaged binaries, so the two platforms ship comparable archives. Local Release builds are untouched and stay debuggable.
- **New scenes lit from below**: the default directional light had its pitch sign inverted and pointed upward. It now shines down at 35° from the front-left of the default view.
- **Linux build**: `raytracing_math.hpp` used `uint32_t` without `<cstdint>`, and with the TBB headers installed libstdc++ runs `std::execution` on oneTBB, which the engine never linked. TBB is now linked when found; otherwise libstdc++ is pinned to its serial backend, so the build never depends on it.
- **Demo dragon missing on Linux**: the scene referenced `dragon.obj` while the file was `Dragon.obj`, which only a case-insensitive file system forgives. The file is now lowercase.
- **LICENSE** still carried the template placeholders instead of the copyright holder.
- **README test instructions** pointed at a stale build folder and listed one of the four tests.

## [1.1.0] - 2026-06-13

The gameplay update. The Lua API grows from a demo-sized surface into a real gameplay API — menus, levels, spawning, collision-driven logic — Play mode gains real-time shadows, and the path tracer becomes a shippable renderer (real-time, retro-resolution) with controls over the noise/speed tradeoff. Exported games can now both *be* games and look like them.

### Added

- **Scene API in Lua**: `Scene.find`/`Scene.find_all` (entity lookup by name), `Scene.create` (empty entity), `Scene.spawn` (clone an existing entity — prefab-style, with fresh script instances, its own asset references, and a live physics body when the simulation is running), and `Scene.load` (**runtime scene switching** — menus and level transitions in exported games). Scene switches are deferred to the end of the frame and rebuild the physics world; in the editor they're treated as runtime transitions, so stopping play still restores the scene you were editing (and Ctrl+S keeps pointing at it).
- **Engine API in Lua**: `Engine.quit()` (closes an exported game; stops play mode in the editor), `Engine.time()`, `Engine.warn`/`Engine.error`.
- **Vector3 math in Lua**: full operators (`+ - * / ==`, unary minus, `tostring`) and methods (`length`, `length_sq`, `normalized`, `dot`, `cross`, `distance`, `lerp`), plus a `Color` type — and the `table` standard library is now open to scripts.
- **Component access from Lua**: Material, point/directional Light and Camera join the Transform (`get_material`, `get_light`, `get_directional_light`, `get_camera` — live references, `nil` when absent), plus `get_name`/`set_name`/`get_id`.
- **Physics from Lua**: `get_velocity`, `apply_impulse`, `set_angular_velocity`, and `teleport` (moves the transform *and* the Jolt body). Engine-side `physics::add_body`/`remove_body` create/remove single bodies mid-play, which is what makes spawned entities physical and destroyed entities collision-free.
- **Music from Lua**: `play_music`/`stop_music`/`pause_music`/`resume_music`.
- **First-person camera support in Lua**: `entity:set_look(yaw, pitch)` aims the entity's Camera from yaw/pitch (degrees, pitch auto-clamped) — a player with a Camera becomes an FPS camera in one call per frame. Paired with `Input.lock_cursor()`/`Input.unlock_cursor()` for mouse-look (the cursor hides and recenters so the `LookX`/`LookY` axes keep flowing); the editor force-unlocks the cursor on Stop so it can never get stranded.
- **Cameras can be child entities**: the camera eye now uses the entity's *world* position (via `TransformComponent::world_position()`) across the rasterizer, the path tracer, `set_look`, and the editor's camera/light gizmos, so a Camera parented to a player at eye height follows the body correctly. Previously the camera always used its local position, so a parented camera rendered (and its gizmo drew) near the origin — the recommended FPS rig (Player body + child PlayerCamera at head height) now works.
- **Per-axis rotation constraints on RigidBody**: **Freeze Rotation X / Y / Z** checkboxes (inspector + serialized), applied through Jolt's `mAllowedDOFs`. Freeze X and Z to keep an upright character from tipping over while it walks — the missing piece for a physics-driven FPS player without a capsule controller.
- **Collision callbacks**: scripts can define `on_collision_enter(self, other)` and `on_collision_exit(self, other)`. A Jolt ContactListener buffers contacts across the worker threads, deduplicates them per entity pair, and the events dispatch right after the physics step (scripts → physics → collision callbacks → transforms). The demo's jump script now does a real grounded check with a contact counter. Body sleeping is disabled: Jolt reports contact removal when an island falls asleep, which would have fired a false exit on every body at rest for half a second.
- **Trigger volumes**: a RigidBody can be marked **Is Trigger** (inspector checkbox, serialized) — overlaps fire the collision callbacks but produce no physical response. Pickups, damage zones, level exits.
- **Raycasts**: `Physics.raycast(origin, direction, max_distance)` in Lua returns the closest hit (`entity`, `point`, `normal`, `distance`) or `nil`; engine-side `me::physics::raycast` underneath.
- **Real-time shadow maps**: the forward renderer (Edit/Play viewport and exported games) now draws directional-light shadows — a depth-only pass from the sun's view into a depth texture, orthographic volume following the camera with texel snapping (no edge shimmer), sampled with 3×3 PCF and a slope-scaled bias. The depth pass reuses the exact geometry path of the main pass. Each DirectionalLight gets **Cast Shadows**, **Shadow Extent** (world-unit area the map covers — sharpness vs reach) and **Shadow Resolution** (512–4096) controls in the inspector, all serialized per light; the path tracer is untouched (it always computed real shadows — Play mode just stops looking flat next to it).
- **RT Play — real-time path-traced play mode**: an "RT" toggle next to the toolbar's RENDER button makes Play render through the path tracer (from the scene's camera, one burst of samples per frame, scene rebuilt every frame). Designed for the retro/pixelated use case: a low Resolution Scale buys the per-frame samples, and a **Lock Noise Pattern** option freezes the residual noise into a stable dither instead of animated static. Samples/frame is tunable live in Raytracer Settings.
- **Raytraced game exports**: a "Raytraced renderer" checkbox in File > Export Game ships the game with the path tracer as its renderer — `game_config.json` carries a snapshot of the Raytracer Settings (resolution scale, samples/frame, bounces, sky, exposure), and the runtime renders at the low internal resolution and upscales with nearest filtering (crisp pixels). Needs GPU compute (OpenGL 4.3); falls back to the CPU tracer where unavailable.
- **Raytracer feature toggles + quality presets**: a Render Features section in Raytracer Settings with four switches — Indirect Lighting (GI), Soft Shadows, Reflections, Refraction — and one-click **Full / Lite / Flat** presets, all feature-matched across the CPU and GPU backends and carried into raytraced game exports. The point is control over the noise/speed tradeoff: every noise source in a path tracer is a *random* sample, so turning off the stochastic features (GI, soft shadows) yields a **noise-free image at one sample per pixel** that runs at full framerate — while mirror reflections and sharp glass stay on, because they're deterministic. The panel shows a live "Noise-free" indicator when the current combo converges instantly. Flat (direct light + hard shadows only) is the ideal renderer for a simple retro game; Lite keeps the ray-traced look (mirrors, glass) without the grain; Full is reference quality.
- **Camera gizmos**: cameras now draw an editor gizmo in Edit mode (wireframe body + FOV-accurate view frustum toward the look-at target, yellow = the active camera) and are click-selectable in the viewport, like lights.
- New headless test suites registered with CTest: `lua_api` (Vector3/Color math, sandboxing, Entity bindings, no-op physics safety) and `physics_events` (contact enter/exit with pair-dedup and net-balance invariants, sensors overlapping without colliding, raycast hits/misses, exit events when a body is removed mid-play including the asleep-body case). The `shader_check` dev tool now validates the lighting vertex/fragment pair as well as the raytracer compute shader.
- **Docs**: a full Lua scripting reference at `docs/LUA_API.md`.

### Changed

- **Physics stepping is hardened against slow frames**: a frame is subdivided into collision steps of at most ~1/60 s (Jolt's recommendation) and clamped after long stalls, so a laggy machine can no longer tunnel fast bodies through thin colliders or make the simulation explode catching up.
- **The game owns the keyboard during Play**: editor shortcuts (gizmo switches Q/W/R/S, Delete/Ctrl+D, save, undo…) are suppressed while playing — they used to fire on the same keys a game reads (WASD overlapped the gizmo switches) and could edit the scene mid-playtest. Only Ctrl+P (stop) stays live. Exported games never had editor shortcuts.
- **Playtest focus**: Play now starts unfocused — the game gets no input and the cursor stays free until you **click the viewport**, and **Escape** hands the mouse back to the editor. This separates the game's own cursor intent (`Input.lock_cursor`/`unlock_cursor`, what a shipped game uses) from the editor's playtest focus (which overrides it while unfocused), so you can tweak Raytracer Settings or panels mid-playtest without the camera following the mouse. Backed by a new `me::input::set_input_gate` that neutralizes all input queries and defers cursor-lock while closed. The editor's own tools are also dormant during Play now — the RMB fly-camera (which used to grab and then release the cursor, unlocking it on a click) and viewport gizmo/click-picking only run in Edit mode, so playtest clicks go to the game, not the editor.

### Performance

- **GPU tracer uniform locations are cached once at shader load** instead of being re-queried (a `glGetUniformLocation` per uniform) every frame — that was ~25 wasted GL round-trips per frame in RT Play and the offline render.
- **RT Play skips the BVH + GPU-buffer rebuild when the scene didn't change.** Each frame hashes the raw bytes of every component the flattener/BVH read (transforms, shapes, models, materials, lights); a camera-only move or a paused game now reuses last frame's structures instead of rebuilding and re-uploading everything. The hash is correct by construction — any edit, or any add/remove (the sparse-set reorders), changes it.
- **SSBO uploads update in place** (`rlUpdateShaderBuffer`) and only reallocate VRAM when a buffer must grow, instead of freeing and re-allocating all seven buffers every frame — so scenes that genuinely change each frame (a moving player) still avoid the per-frame alloc churn.

### Fixed

- **First-person view no longer "bumps" when you stop moving**: `set_look` runs before physics moves the body, so it aimed the camera from a one-frame-stale eye while the renderer used the current one — with a near look-target that tilted the view a few degrees while moving and snapped straight on stop. The target is now placed far down the view ray, making the sub-frame eye shift angularly negligible.
- **Raytraced exports guard against stale runtimes**: exporting copies the prebuilt `game` runtime sitting next to the editor — if that binary predates the raytraced renderer, the shipped game silently fell back to raster. The runtime now embeds a capability marker (`me-runtime-cap:raytraced;`, logged at boot), and the export refuses a raytraced package when the runtime lacks it, telling you to rebuild the `game` target. Exported games also echo engine logs to stdout now — load errors used to vanish (only the editor's console panel subscribed to them).
- **Console log spam**: the raytracer logged "GPU Buffers Flattened" and "SSBOs Uploaded" on every accumulation reset — which RT Play turns into an every-frame loop. Flatten stats now log only when the scene's shape actually changes, and the redundant upload line is gone. Same pass for the other frame-rate offenders: a script whose `update` keeps erroring logs the error **once** (suppressed until the file is edited — hot-reload re-arms it) instead of flooding at 60 Hz, and `get_transform()` on a destroyed entity just returns nil (the documented contract) instead of logging an error per call.
- **Exported games no longer draw the editor grid**: `render_world` drew it unconditionally; the grid is now drawn by the editor itself, in Edit mode only.
- **Cloned entities no longer share native handles**: duplicating (editor) or spawning (Lua) an entity with a Model/AudioSource/BackgroundMusic now acquires its own ref-counted asset reference — a raw handle copy meant the asset was released twice when both entities died, unloading it while still in use.
- **Cloning a RigidBody mid-play no longer shares the source's Jolt body** (two entities fought over one body); the clone gets its own.
- **Destroying an entity (or removing its RigidBody) during play removes its Jolt body** — previously the invisible body stayed behind and kept colliding.
- **Scene loads release the outgoing scene's asset handles** — switching scenes used to pin every model/sound of the old scene in memory for the rest of the session.

## [1.0.0] - 2026-06-12

The first stable release. The identity is complete and shipping: *build a scene once — press Play to run it as a game, or press Render to path-trace it into stills and animations.* Both halves produce standalone artifacts (exported games, rendered image sequences), the editor is undo-safe end to end, and the whole thing packages into a redistributable zip.

### Added

- **Demo project**: new projects are seeded with a showcase scene — glass and mirror spheres, a gold dragon model, an emissive cube, a roughness lineup, and a physics cube with a Lua jump script + sound (press Play, hit SPACE). A sample animation sidecar (camera dolly + emission ramp) is included, ready for Render Animation. `Ctrl+N` still creates a minimal clean scene.
- **App icon**: the editor and game executables carry the engine icon (play triangle + render orb), and the editor sets it as the window/taskbar icon at runtime.
- **Help menu**: a Controls cheat-sheet window (every shortcut) and the About dialog.
- **Cross-platform groundwork**: macOS caps OpenGL at 4.1, so the build now selects the GL version per platform (the GPU path-tracer backend is unavailable on Apple platforms; the raytracer detects this at runtime and the CPU backend keeps working). AVX2 is only requested on x86-64, unblocking ARM builds.

### Changed

- **The editor ships as `MiniEngine.exe`** (the product name) instead of `editor.exe`.
- A missing game runtime at export now explains the fix for packaged installs, not just source builds.

### Fixed

- **Transform hierarchy cycle guard**: a corrupt or hand-edited scene file containing a parent cycle no longer overflows the stack — the loop is broken with a warning, cycle "islands" still update standalone, and entities whose parent id doesn't resolve are treated as roots instead of freezing forever.
- **Scene loading resilience**: a malformed component is logged and skipped instead of aborting the whole scene load.
- **The last non-undoable edits**: hierarchy drag-drop reparenting (including Unparent) and Lua script attach/detach now go through the command history.
- New headless `animation_eval` test suite pins down keyframe interpolation, easing, clamping and JSON-lerp semantics (registered with CTest).

## [0.17.0] - 2026-06-11

The release-readiness update: the engine's second front-end (the game runtime) ships, and the project gains the release hygiene expected of a 1.0 candidate.

### Added

- **Game runtime (`game/`)**: a standalone `me::Application` front-end with no editor and no ImGui. It reads `game_config.json`, mounts the packaged assets, loads the boot scene and runs it in play mode — physics, Lua scripts and 3D audio — rendered from the scene's active `CameraComponent` (with a safe fallback view when a scene has no camera).
- **File > Export Game…**: packages a standalone game Godot-style — the prebuilt runtime is copied and renamed, engine shaders and the project's assets are copied next to it, and a `game_config.json` records window settings and the boot scene. Native folder picker, boot-scene selector, no compilation at export time.
- **LICENSE**: the project is now formally MIT licensed.
- **Versioning**: single-source version constant (`core/version.hpp`), a Help > About dialog in the editor, and this changelog brought back into service.
- **Scene format version field**: scene files now carry `"version"`, so future format changes can be migrated (or at least warned about) instead of silently misread.
- **Packaging**: CMake install rules + CPack produce a redistributable zip (editor + game runtime + assets + docs) via `cpack -G ZIP`.

## [0.16.0] - 2026-06-11

The identity update: the engine now states — and shows — what it is: *build a scene once; press Play to run it as a game, or press Render to path-trace it into film.*

### Added

- **Per-mode workspaces**: Edit and Render modes each remember their own panel set (View > Panels) and dock layout, swapping automatically on mode change. Render mode drops the content browser/console and brings in the animation timeline and raytracer settings.
- **Mode visual identity**: color-coded viewport frame (green = playing, purple = rendering), a toolbar mode badge, and the mode in the window title.
- **Shipped default layouts**: fresh installs start with the layouts under `editor/assets/layouts/` (exported via Layout > Save As Shipped Default), so the first run looks like the author's setup.
- **Explicit-save layout model**: ImGui's continuous ini autosave is disabled; layouts persist only when saved (Layout > Save Layout), with in-session memory across mode switches and a Reset to Default.

### Changed

- **Asset ownership**: the runtime shaders (lighting + raytracer compute) moved from `editor/assets/` to `engine/assets/` — they were always loaded through the `engine://` mount and belong to the engine, not the editor.
- The editor's offline-render flows (PNG export + animation render) moved into their own translation unit (`editor_offline_render.cpp`).
- README/ARCHITECTURE rewritten around the one-scene-many-consumers identity.

## [0.15.0] - 2026-06-11

The animation update: keyframe the camera, the environment and entity components, then render the result as an image sequence.

### Added

- **Keyframe animation**: camera track (position, look-at, FOV, exposure, aperture, focus distance), environment track (sky horizon/zenith colors, sky intensity, ambient — sunsets are two keys), and entity tracks that animate whole components (Transform, Material, shapes, lights) through the component registry — captured as JSON snapshots with every numeric field interpolated, zero per-component animation code.
- **Timeline panel**: a real timeline with a time ruler, scrubbing playhead, draggable keyframe diamonds, per-key easing (linear/smooth), right-click context menus, double-click to jump, Ctrl+scroll zoom with pinned track labels, and direct value editing for camera/environment keys. All keyframe edits are undoable.
- **Animation preview**: plays in the Edit viewport in real time, and inside the path tracer in Render mode (one progressive sample per frame).
- **Offline animation render**: renders frame-by-frame at export resolution/samples into `renders/anim_<timestamp>/frame_0001.png …` with per-frame and per-sample progress, cancel support, and the ffmpeg one-liner logged for joining into a video.
- **Animation persistence**: tracks save to a `<scene>.anim.json` sidecar with the scene; entity tracks re-bind by entity name across scene loads.

## [0.14.0] - 2026-06-10

The editor quality-of-life update: undo for everything, real scene management, and an editor that no longer burns the GPU while idle.

### Added

- **Structural undo/redo**: adding/removing components, creating/deleting/duplicating entities — all undoable. Deleting an entity snapshots every component plus hierarchy links; undo restores it and re-claims its children.
- **Scene management**: File > Open Scene, Save Scene As (Ctrl+Shift+S), an unsaved-changes guard on Exit/New/Open, and a dirty marker (`*`) in the title bar.
- **Hierarchy polish**: inline rename (F2 / double-click), Duplicate and Rename in the context menu, and an Edit menu with Undo/Redo/Duplicate/Delete.
- **Inspector precision**: hold Alt for 10x finer drag control on every field; gizmo snapping with Ctrl was joined by camera speed modifiers (Shift = sprint, Ctrl = precision) and scroll-to-tune fly speed with an on-screen toast.
- **Stats overlay** (View > Stats Overlay): FPS/frame time, entity count, and raytracer resolution/backend/sample progress in Render mode.

### Changed

- **Frame pacing**: the editor was running uncapped; Edit/Play now cap to the monitor refresh rate and Render mode uncaps (every frame is a path-tracer sample).
- Scene loads route through one guarded path; opening a scene from the content browser previously left Ctrl+S pointed at the *old* scene file (a data-loss bug) and kept a stale undo history that could resurrect entities from the previous scene.
- Component removal now releases native handles (models/audio) through the component registry, fixing leaks when removing asset-backed components.
- All non-vendor compiler warnings fixed; builds are warning-clean.

## [0.13.0] - 2026-06-10

The path tracer realism update, plus a hardened offline export pipeline.

### Added

- **Soft shadows**: point lights gained a radius and directional lights an angular size; shadow rays sample the light's disk/cone, so shadows soften with distance.
- **Physical glass**: Fresnel (Schlick) reflectance at interfaces and Beer–Lambert absorption through the interior — tinted glass darkens with thickness and its cast light takes the glass color. A per-material **Tint Strength** scales the absorption density (0 = always clear). Inverse-square falloff for point lights.
- **Depth of field**: thin-lens aperture + focus distance with **click-to-focus** in the render view; exposure control; **firefly clamp** to suppress bright noise specks.
- **Camera component panel** in the inspector, and play mode now renders from the scene's active camera instead of the editor fly-cam.
- **Export estimates**: the export dialog shows MP/sample, approximate VRAM and workload warnings, recommending a backend when settings are heavy.

### Fixed

- **GPU driver resets on heavy exports (TDR)**: the compute dispatch is now split into row bands sized against the bounce count, so no single dispatch can outlive the OS GPU watchdog. High-resolution GPU exports no longer crash the app.
- **Analytic cube interior hits**: rays starting inside a cube (refraction) reported no exit hit, so glass cubes never tinted — both backends now fall back to the exit face, matching the sphere's behavior.
- **Depth-of-field lens sampling** was per-frame instead of per-pixel, making the whole image lurch while accumulating instead of blurring.
- **Export correctness**: exports previously rendered at viewport resolution regardless of the dialog settings (the viewport size tracker fought the export resize), and the viewport pass kept rendering during exports. Offline renders now own the raytracer, pause the viewport, restore every overridden setting, and support cancel.

## [0.12.0] - 2026-06-09

The architecture update: one registration per component now drives everything, and the GPU path tracer becomes the default backend.

### Added

- **Component registry** (`me::ecs`): a single per-component registration providing has/save/load/clone/remove/on-destroy operations. Scene serialization, entity duplication, native-handle cleanup — and later undo and animation — all derive from it.
- **GPU compute path tracer** as the default backend, mirroring the CPU feature set (BVH/BLAS traversal, NEE direct lighting, progressive accumulation, ACES, Halton AA), with shared scene flattening into SSBOs.
- **Headless tests**: a scene save→load→save round-trip test (CTest) and a compute-shader compile check used to validate GLSL changes without driving the editor.

### Changed

- Scene save/load rewritten on top of the registry with a three-pass load (create + id map, load components, relink hierarchy).
- One canonical per-frame order (`world_update`): scripts → physics → transforms, removing a one-frame physics lag.
- The inspector was rebuilt around a component table (single source of truth for panels and the Add Component menu) with RAII section headers fixing a latent ImGui tree-stack imbalance.
- OpenGL 4.3 is requested through raylib's own configuration knob instead of a leaky global define.

### Removed

- The dormant 2D component scaffolding (Shape2D/Camera2D/Sprite) — the engine is 3D-focused; 2D can return as ordinary registry entries when wanted.

### Fixed

- `me::audio::update()` was never pumped, so streamed music stalled after a few seconds.
- Entity duplication and deletion now go through the registry (duplicating an entity previously aliased the source's children list; deletion leaked native handles).

## [0.11.1] - 2026-06-08

### Added:

- **Glass & Refraction**: Introduced `transmission` and `ior` (Index of Refraction) to `MaterialComponent`, allowing for realistic rendering of transparent materials like glass, water, and diamonds.
- **Physical Light Support**: Upgraded Point and Directional light intensity calculations to work in Linear Space (sRGB-to-Linear conversion), resulting in more vibrant and physically accurate lighting.
- **ACES Filmic Tonemapping**: Implemented ACES curve for HDR-to-LDR mapping, fixing blown-out highlights and color desaturation ("washed-out" look).
- **QMC Anti-Aliasing**: Integrated Halton sequence for camera ray jittering, significantly improving edge quality and pixel distribution.
- **Fast RNG**: Replaced standard library random with a high-performance PCG hash for bounce rays, significantly reducing noise and improving performance.

### Changed:

- **BLAS Acceleration**: Upgraded `TriangleBVH` from a brute-force list to a structured BVH tree, enabling real-time raytracing for high-poly 3D models.
- **Raytracer Pipeline**: Refactored the raytracing pipeline to use physically-based material properties (Linear space conversion) and refined the integration logic to prevent double-gamma errors.
- **Renderer Stability**: Fixed a bug where primitive shapes in the OpenGL editor would inherit material uniforms from subsequently drawn 3D models.

## [0.11.0] - 2026-05-08

### Added:

- **Raytracing System**: Initial implementation of the CPU-based path tracer.
- **Render Mode**: Introduced a "RENDER" button to toggle between the rasterized editor view and the path-traced viewport.
- **BVH System**: Built a Two-Level Acceleration Structure (TLAS/BLAS) to support real-time raytracing of primitives (`Sphere`, `Plane`, `Cube`) and custom 3D models (`Model3DComponent`).
- **Export**: Added functionality to export the accumulated raytraced result to a high-quality PNG file.

## [0.10.0] - 2026-05-24

A monumental update that transforms the engine from a static visualizer into a fully interactive simulation. This release integrates a AAA physics backend (Jolt Physics), establishes a bidirectional bridge between the ECS and the physics world, and introduces a hot-reloading Lua scripting environment to drive gameplay logic.

### Physics Engine & ECS Integration

- **Jolt Physics Integration:** Successfully integrated the Jolt Physics backend. The engine now manages dedicated physics lifecycles (`init`, `on_play`, `on_stop`, `shutdown`) and dynamically calculates thread pooling (`hardware_concurrency`) to prevent zero-thread crashes on low-core machines.
- **Rigid Body Dynamics:** Introduced the `RigidBodyComponent` with full support for `Dynamic`, `Static`, and `Kinematic` motion types. The physics system automatically calculates inertia, overrides zero-mass dynamics to prevent divide-by-zero crashes, and seamlessly synchronizes mathematical reality back to the visual `TransformComponent` every frame.
- **Collision Primitives:** Added `BoxColliderComponent` and `SphereColliderComponent`. Colliders automatically inherit scale from the entity's transform and feature built-in safety nets that block the creation of illegal zero-thickness physics shapes.

### Editor UX & Physics Tooling

- **Real-Time Physics Debug Renderer:** Added a custom OpenGL matrix-hacking debug drawer that overlays exact physics hitboxes onto visual meshes. Hitboxes are color-coded by state (Green for Dynamic, Red for Static, Blue for Kinematic) to allow level designers to read the simulation at a glance.
- **Per-Collider Debug Toggles:** The Inspector now features a `show_debug` toggle for all collision components, allowing users to isolate and debug specific hitboxes without cluttering the entire viewport.
- **Deterministic Debug Stepping:** Upgraded the Editor's Play/Pause state machine. Pressing the "Step" button while the simulation is paused now feeds the physics engine a hardcoded fixed timestep (`1/60th` of a second), allowing for perfectly predictable, frame-by-frame physics debugging.
- **Non-Fatal Asserts:** Overwrote Jolt's internal `AssertFailedImpl`. Mathematical errors (like invalid quaternions) now gracefully report to the Editor Console as red `[JOLT ASSERT]` logs instead of triggering a C++ `__debugbreak()` and crashing the application.

### Lua Scripting & Input Bridge

- **Lua Hot-Reloading Environment:** Integrated `Sol3` to build a sandboxed Lua scripting pipeline. The `ScriptComponent` now tracks file modification timestamps, allowing gameplay programmers to save a `.lua` file in VS Code and instantly see the changes execute in the engine without recompiling.
- **The Physics-Script Bridge:** Exposed physical impulse commands to the Lua environment. Scripts can now call `entity:set_velocity(x, y, z)` to safely wake up Jolt bodies and apply forces directly to the ECS.
- **Action/Axis Input Manager:** Completely decoupled hardcoded key presses into a professional Action/Axis mapping system. Lua scripts now query logical events (e.g., `Input.action_pressed("Jump")`), paving the way for future custom keybindings.

### Scene Management & Logging

- **State Transition Logging:** The Editor Toolbar now broadcasts state changes directly to the console (`Mode set to: PLAYING` / `EDIT`), drastically improving feedback when hot-swapping between simulation and level design modes.

## [0.9.0] - 2026-05-23

A massive overhaul of the visual pipeline, replacing Raylib's default rendering with a custom GPU-accelerated Blinn-Phong lighting system. This update significantly upgrades the Editor's visual fidelity and introduces professional-grade graphics debugging tools.

### Graphics & Lighting Pipeline

- **Custom Blinn-Phong Shader:** Replaced the default rasterizer with a custom GLSL vertex and fragment shader pipeline. The engine now calculates accurate diffuse and specular highlights based on the camera's view direction and the normal vectors of 3D models.
- **Multi-Light Architecture:** The renderer now extracts lighting data from the ECS and injects it into GPU uniform arrays, supporting up to 8 simultaneous `LightComponent` point lights per scene with physically based distance attenuation (falloff).
- **Directional Global Illumination:** Added a `DirectionalLightComponent` (The Sun). The shader calculates the forward vector from the Entity's rotation matrix and applies a baseline Ambient Light pass to simulate basic Global Illumination, preventing pitch-black shadows on unlit faces.

### Editor UX & Graphics Tooling

- **Lit / Unlit Render Modes:** Added a professional viewport toggle (`View -> Lit Mode`). The engine now caches Raylib's default internal shader on boot, allowing level designers to hot-swap materials and bypass lighting math to debug raw geometry.
- **Visual Editor Gizmos:** Invisible entities now have a physical presence in the editor. Point lights render as wireframe spheres, and Directional Lights render as spheres with dynamic vector arrows that perfectly track the light's orientation in real-time.
- **Gizmo Raycasting:** Upgraded the Viewport's 3D mouse-picking algorithm. The raycaster now successfully detects collisions against Editor Gizmos, allowing users to click and select Lights directly in the 3D scene view instead of relying solely on the Hierarchy panel.
- **Default Scene Overhaul:** Pressing `Ctrl+N` now spawns a mathematically correct mid-day lighting setup (a Directional Light pitched at -45 degrees) rather than a floating point light, ensuring new scenes are instantly ready for DCC asset placement.

### Scene Management & Serialization

- **Data-Oriented Serialization:** Upgraded the `scene_manager` to support the expanded ECS. The JSON serializer now correctly reads/writes state data for the new `LightComponent`, `DirectionalLightComponent`, `CameraComponent`, `Camera2DComponent`, and `Shape2DComponent`.
- **Entity Duplication Polish:** Bulletproofed the `Ctrl+D` duplication shortcut. The copy logic now deeply clones all new rendering and lighting components, and correctly ignores ImGui hover states to prevent the shortcut from silently failing when the mouse is over the viewport.

## [0.8.0] - 2026-05-22

A massive architectural refactor introducing decoupled communication, AAA-standard Editor QoL features, and real-time Hot-Reloading, solidifying the engine as a professional Digital Content Creation (DCC) tool.

### Engine Architecture & Performance

- **Type-Erased Event Bus:** Implemented a robust Publish/Subscribe `EventBus` using variadic templates and `std::type_index`. Subsystems (like Audio, Physics, and Editor UI) are now strictly decoupled, communicating via `LogEvent`, `SceneLoadedEvent`, and `PlayStateChangedEvent` without circular dependencies.
- **Time Controls (Pause & Step):** Upgraded the engine's core loop with time manipulation. Added Pause and Step-Forward functionality, allowing the engine to freeze the `dt` passed to Lua scripts and Physics while keeping the Editor Camera fully active.
- **TRS Matrix Optimization:** Fixed a severe performance bottleneck where the renderer was calculating Transform matrices every frame. Matrix multiplication (Scale -> Rotation -> Translation) is now isolated within the `TransformSystem` and safely gated behind an `is_dirty` flag and `Vector3Equals` checks.

### Editor UX & QoL Polish

- **DPI-Aware UI Scaling:** Replaced hardcoded pixel sizes with dynamic `ImGui::GetFrameHeight()` math. The Editor UI now perfectly scales from 75% to 200% without clipping, and the user's preferred scale is persistently saved in `engine_config.json`.
- **Advanced Drag & Drop:** - **OS-Level Import:** The engine intercepts Windows Explorer `IsFileDropped()` events, seamlessly cloning externally dragged files directly into the active project's `assets/` directory.
    - **Internal Payload Routing:** Implemented `ImGuiPayload` to allow dragging 3D models and `.lua` scripts from the Content Browser directly onto Entity components in the Inspector.
- **Console Panel:** Built a standalone terminal window that subscribes to internal engine logs. Features auto-scrolling, warning/error color coding, and visual separation for `[LUA]` specific print outputs.
- **Hierarchy & Inspector Polish:** - **Context Menus:** Added Right-Click menus to the Hierarchy for creating empty entities and deleting existing ones.
    - **Collapsible Components:** Upgraded the Inspector with `ImGuiTreeNodeFlags_Framed`, turning components into clean accordion menus while maintaining right-aligned delete buttons.
- **Viewport Tools:** Added an infinite 3D grid (`DrawGrid`) to ground the scene visually. Implemented `Ctrl + D` for instant Entity duplication, and the `'F'` key shortcut to instantly calculate pitch/yaw math and snap the Editor Camera to the selected object.

### Scripting & Tooling

- **Lua Hot-Reloading:** The engine now polls the OS for `.lua` file timestamps twice a second. Saving a script in an external IDE (like VS Code) triggers an instant, seamless memory wipe and reload of the Lua environment *while the game is running*.
- **Syntax Error Trapping:** A broken Lua script will no longer crash the C++ core. Syntax errors are caught via `sol::error` and neatly piped to the Editor's Console Panel as red text.
- **Multi-Script Support:** Modified the `ScriptComponent` to hold a `std::vector` of script instances, allowing a single entity to run multiple decoupled Lua behaviors simultaneously.

### Bug Fixes & Memory Safety

- **Asset Memory Leaks:** Fixed a GPU leak in the Inspector. Deleting a `Model3DComponent` or overriding it via drag-and-drop now correctly fires `me::assets::release()` to decrement the reference counter and safely unload the asset from VRAM.
- **ECS Iterator Invalidation:** Prevented mid-frame memory crashes by implementing a deferred deletion tracker (`s_EntityToDelete`) for the UI, and reverse-loop iteration in the `ScriptSystem` to safely handle entities calling `destroy()` on themselves.

## [0.7.1] - 2026-05-12
Major upgrades to the Editor UX, Asset Management, and Project Workflow, transitioning the engine into a true multi-project software tool.

### Project Management & VFS
- **Project Hub:** Decoupled game data from the CMake build folder. The engine now boots to a Hub that allows creating or loading Unity-style project directories (assets/scenes, assets/models, etc.) safely on the user's hard drive.
- **Native OS Dialogs:** Integrated portable-file-dialogs using a clean wrapper pattern (to prevent windows.h macro collisions with Raylib) for native OS folder browsing right from the Hub.
- **Virtual File System (VFS):** Built a custom me::vfs subsystem. The engine now seamlessly maps virtual prefixes (engine:// for editor UI, game:// for user projects) to absolute physical paths, completely isolating internal engine assets from user game data.

### Asset Pipeline & Components
- **3D Asset Manager:** Expanded the Asset Manager to natively support loading and caching .glb and .obj files into Raylib Model structs. Implemented reference counting to share memory across identical instantiated models and properly unload them on engine shutdown.
- **Component Symmetry Refactor:** Renamed rendering components to clearly separate procedural math shapes from disk-loaded assets: Shape2DComponent, Shape3DComponent, Sprite2DComponent, and Model3DComponent.
- **Inspector Blindspot Fixed:** Upgraded the ImGui Inspector to dynamically recognize and edit properties for the newly added procedural shapes and 3D models.

### Editor Features & UX
- **Play / Stop Mode:** Implemented a non-destructive live-testing workflow. Clicking "Play" saves a pristine .temp_play.json snapshot and allows Lua scripts to manipulate the ECS. Clicking "Stop" freezes time and instantly restores the original pre-play ECS state.
- **Content Browser Panel:** Built an interactive, grid-based file explorer. Features smart color-coding based on file extensions and double-click interactions (double-clicking a .glb automatically spawns it at the origin; double-clicking a .json instantly loads the level).
- **Panel System Architecture:** Eliminated the "God Function" anti-pattern in on_render(). Extracted the ImGui UI into standalone, isolated classes (SceneHierarchyPanel, ContentBrowserPanel) that communicate with the core Editor App via std::function callbacks.
- **Professional Theming: O**verhauled the raw ImGui default style with a customized, rounded dark theme featuring custom UI accents and layout saving/loading via the Menu Bar.
- **Safe Scene Creation:** Replaced immediate scene wipes with a blocking ImGui Popup Modal for creating new scenes, ensuring files are properly named and automatically saved into the VFS before clearing the active world.

## [0.7.0] - 2026-05-10
Huge scope change. Mini Engine Raylib is now not an engine as a library, but its own engine executable with a GUI editor.

### Architecture & Scope
- **Standalone Editor:** Replaced the C++ Sandbox approach with a dedicated `EditorApp`. The engine is now driven by a GUI layer acting as a toolset over the core logic.
- **Data-Driven Scenes:** Completely removed C++ `Scene` class inheritance (e.g., `TestScene`). Implemented a purely functional `scene_manager` that constructs levels dynamically from JSON files directly into the ECS.
- **Engine Loop Split:** Moved core system updates (like `script_update`) directly into the `engine.cpp` main loop, while leaving rendering logic flexible for the application/editor to control.

### Editor Features
- **ImGui Viewport:** The game now renders into a dynamically resizing `RenderTexture2D` embedded within a Dear ImGui "Scene View" window, rather than full-screen.
- **Hierarchy & Inspector:** Added UI windows to list all ECS entities and live-edit their internal memory (Position, Rotation, Scale) using ImGui drag sliders.
- **Decoupled Editor Camera:** Extracted the free-fly camera out of the game's ECS. The Editor now uses its own private components, ensuring "Save Scene" doesn't write editor tools into the game data.
- **Input Routing:** Game inputs are intelligently blocked when ImGui has focus. The Editor Camera is activated (and the mouse cursor locked/hidden) only while holding Right-Click over the Scene View.
- **Main Menu Bar:** Added File menu options for "New Scene", "Save Scene", and "Load Default Scene", with auto-population of default primitives on start.

### Engine & ECS
- **Tag Component:** Added `me::components::TagComponent` to give entities human-readable names in the UI.
- **Serialization Expansion:** Expanded JSON `save()` and `load()` to support `TagComponent`, `ScriptComponent`, and `MeshRendererComponent` (resolving narrowing cast issues with Raylib colors).
- **Script Caching:** Optimized the `ScriptSystem` to cache Lua `update` function pointers upon initialization, preventing severe performance drops from string-based lookups every frame.
- **Memory Safety:** Transitioned the Lua `sol::state` manager from raw pointers to `std::unique_ptr` to guarantee clean destruction.

### Dependency Management
- **ImGui Vendoring:** Dropped `vcpkg` for ImGui. Switched to a manual vendor approach (`vendor/imgui`) alongside `rlImGui` to guarantee internal header (`imconfig.h`) compatibility.

## [0.6.0] - 2026-05-07
### Added
- **Lua Scripting Support:** Lua can now be used to give costum scripts to an entity.

## [0.5.1] - 2026-04-25
### Added
- **Scene Systems:** `me::Scene` now natively manages user-defined ECS systems. Added the `add_system<T>(Args&&...)` template method to easily instantiate and attach gameplay systems to a specific scene.

### Changed
- **System Architecture:** Refactored `me::System` to align with a purer ECS philosophy. Systems no longer hold a stateful reference to the `Registry` in their constructor.
- **System API:** The `on_update` signature was updated to receive the registry dynamically: `virtual void on_update(Registry& registry, float dt) = 0`.
- **Scene Execution:** `me::Scene::on_update(float dt)` now automatically fetches the global registry and iterates through all attached user systems, executing them in the order they were registered.

### Removed
- **System Render:** Removed `on_render()` from the base `me::System` interface to strictly enforce the engine's pipeline rules (Simulation/Logic runs first, Rendering is handled automatically by the engine at the end of the frame).

## [0.5.0] - 2026-04-25
Mini Engine Raylib went through a huge code refactor and overhaul.

## [0.4.1] - 2026-02-01
### 3D Transformation
- **Core Pivot:** The engine is now natively 3D.
- **Transform:** Replaced `Transform2D` with `Transform`. Now supports `x, y, z`, Euler rotation (`rotX, rotY, rotZ`), and 3D scale.
- **Rendering:** Removed `Render2D` and `SpriteRenderer`. Added `Render3D` and `MeshRendererComponent` (supporting `Cube`, `Sphere`, and `Plane` primitives).

### Added
- **Camera System:** Added `me::camera::UpdateFreeFly()` for decoupled FPS-style camera movement (WASD moves flatly, Mouse looks freely).
- **Camera Helpers:** Added `me::camera::LookAt()` to automatically calculate Pitch and Yaw to face a target position.
- **Input Defaults:** Updated `InputDefaults` to support 3D axes (`MoveZ` on W/S, `MoveY` on Q/E).

### Changed
- **Serialization:** Updated `Scene::Save` and `Scene::Load` to handle the new 3D component structures (JSON format updated).
- **Entity Creation:** `CreateEntity` now attaches a 3D `Transform` by default.

### Removed
- **2D Systems:** Temporarily removed `Physics2D`, `Animation`, and `DebugDraw` from the build pipeline to facilitate the 3D transition.

## [0.4.0] - 2026-01-28
### Architectual Refactor
- **Namespace Organization:** Moved core systems into dedicated namespaces (`me::physics`,  `me::lifetime`,  `me::animation`) to replace the generic `me::systems` prefix.
- **Decoupling:** Removed gameplay-specific components (`Projectile`,  `Hittable`,  `Health`) from the core engine. These are now implemented as user-defined components in the Sandbox to demonstrate engine extensibility.
- **Cleanup:** Deleted `ProjectileSystem` source and headers from the engine core.

### Added
- **Debug Colors:** Added `me::Color` fields to `AabbCollider` and `CircleCollider` components, allowing per-entity debug visualization colors.
- **Color API:** Added `ToHex()` and `ToHexRGB()` helper methods to `me::Color`.
- **Sandbox Implementation:** Implemented a robust "Game Loop" pattern in the Sandbox (`Input` -> `Logic` -> `Physics` -> `Reaction` -> `Render`) and added custom `Health` and `Projectile` logic.

### Changed
-   **Debug Drawing:** Updated `DebugDraw` to internally handle `me::Color` to Raylib conversion, preserving the engine's abstraction layer.
-   **System API:** Renamed system update functions to a standardized `Update(dt)` (e.g.,  `me::physics::Update`).

## [0.3.0] - 2026-01-19
### Architectual Overhaul
- **Pure ECS Transition:** Refactored the core Engine to use a generic Registry with `Pool<T>`. Components are no longer hardcoded in the engine maps.
- **System Architecture:** Logic moved from Scene/Object classes into pure Systems (`ProjectileSystem`, `LifetimeSystem`, `CameraFollowSystem`, etc.).
- **Entity API:** Updated `Entity` wrapper to use template methods (`Add<T>`, `Get<T>`) for cleaner, type-safe component access.

### Added
- **New Components:** `Lifetime`, `Health`, `Hittable`, `Projectile`, and `AsteroidData` (example).
- **Scene Customization:** Added `virtual me::Color GetClearColor()` to `GameScene`, allowing scenes to control their own background color dynamically.
- **Scene Management:** Added `me::scene::manager::UnloadCurrent()` to ensure clean shutdown when quitting or transitioning.
- **Collision Debugging:** Updated DebugDraw to iterate generic pools, allowing visualization of any collider type automatically.

### Changed
- **Sandbox Reset:** Completely cleared the sandbox project to provide a clean "TestBed" template for new users, removing the hardcoded Asteroids game logic.
- **Camera Logic:** `Camera2D` component no longer holds position/rotation. The camera now uses the standard `Transform2D` component for movement, unifying it with other entities.
- **Rendering:** `Render2D` now correctly reads the active camera's `Transform2D` for view calculation.

### Removed
- **Hardcoded Logic:** Deleted `LaserProjectile`, `Asteroid`, and `Player` classes from the engine core. These are now implemented via Systems and Components in the game layer.
- **Legacy Helpers:** Removed old `Attach` camera functions in favor of standard ECS parenting/following.

## [0.2.0] - 2025-11-05
### Added
- `GameApp` class and `me::Run(...)` helper to own the main loop and lifecycle.
- Scene orchestration layer with `GameScene` interface (`OnEnter`, `OnExit`, `OnUpdate`) and `me::scene::manager` for named scene switching.
- Automatic scene file creation under `/scenes/` when registering scenes, including a default active `Camera2D` entity.
- Entity naming and lookup helpers (`SetName`, `GetName`, `FindEntity`) for easier game-side logic.
- `GameScene::SaveSelf()` convenience for saving the current world back to its scene file.
- Improved example game setup using `MyGame : GameApp` with `Base` and `Space` scenes.

### Changed
- Centralized component storage into a shared `Registry`, simplifying ECS internals and iteration.
- Scene loading/saving now consistently targets the `/scenes/<filename>.json` directory.
- SpriteRenderer removal now releases texture references correctly, improving asset lifetime management.

### Fixed
- Potential texture leaks when destroying entities with sprite components.
- Various small stability and API consistency issues revealed while wiring real game flow.

## [0.1.0] - 2025-10-18
### Added
- Initial public release of MiniEngine  
- Core ECS system and entity management (Entity, Components, Registry)  
- 2D Rendering with sprite layers and cameras  
- Scene serialization to JSON  
- Input system with digital axes and actions  
- Simple AABB physics and velocity integration  
- Asset management with reference counting  
- Basic animation system  
- Camera follow and multiple viewport support  
- Skeleton game loop and sample scene

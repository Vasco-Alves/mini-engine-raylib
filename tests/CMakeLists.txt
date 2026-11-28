# Headless tests for the engine (no window / GPU / audio device required).

add_executable(scene_roundtrip_test scene_roundtrip.cpp)

# raylib is PRIVATE-linked into `engine`, so it isn't propagated transitively;
# link it (and Jolt) explicitly to resolve the symbols engine.lib references.
target_link_libraries(scene_roundtrip_test PRIVATE engine raylib Jolt)

add_test(NAME scene_roundtrip COMMAND scene_roundtrip_test)

# Headless animation-evaluator tests (keyframe lerping, easing, JSON lerp).
# Uses the editor's scene_animation.hpp header, hence the extra include dir.
add_executable(animation_eval_test animation_eval.cpp)
target_include_directories(animation_eval_test PRIVATE "${CMAKE_SOURCE_DIR}/editor/include")
target_link_libraries(animation_eval_test PRIVATE engine raylib Jolt)

add_test(NAME animation_eval COMMAND animation_eval_test)

# Headless gameplay-Lua-API tests (Vector3/Color maths, sandbox, Entity bindings).
add_executable(lua_api_test lua_api.cpp)
target_link_libraries(lua_api_test PRIVATE engine raylib Jolt)

add_test(NAME lua_api COMMAND lua_api_test)

# Headless collision-event + raycast tests (Jolt world, no window needed).
add_executable(physics_events_test physics_events.cpp)
target_link_libraries(physics_events_test PRIVATE engine raylib Jolt)

add_test(NAME physics_events COMMAND physics_events_test)

# Headless tests for the path tracer's GGX BRDF: sampling weights against the
# evaluated BRDF and pdf, reflected energy, finite results at the extremes.
add_executable(brdf_test brdf.cpp)
target_link_libraries(brdf_test PRIVATE engine raylib Jolt)

add_test(NAME brdf COMMAND brdf_test)

# Headless tests for the path inspector: a recorded path adds up to its sample,
# lands where it should and samples the lights (CPU tracer, no window or GPU).
add_executable(path_record_test path_record.cpp)
target_link_libraries(path_record_test PRIVATE engine raylib Jolt)

add_test(NAME path_record COMMAND path_record_test)

# Headless tests for the debug views: the heat scale, the BVH's counted query
# and probe_pixel's normals, colours, costs and bounces (CPU tracer, no window).
add_executable(debug_views_test debug_views.cpp)
target_link_libraries(debug_views_test PRIVATE engine raylib Jolt)

add_test(NAME debug_views COMMAND debug_views_test)

# Dev tool: regenerates the specular albedo table in raytracing_math.cpp from
# the GGX lobe itself; run it after changing the BRDF or its sampling
# (specular_albedo_lut <repo root>). Writes files, so not in CTest.
add_executable(specular_albedo_lut specular_albedo_lut.cpp)
target_link_libraries(specular_albedo_lut PRIVATE engine raylib Jolt)

# Dev tool: compiles the raytracer compute shader to validate GLSL edits. Opens a
# brief GL window (compute needs a 4.3 context), so it's not registered with CTest.
add_executable(shader_check shader_check.cpp)
target_link_libraries(shader_check PRIVATE raylib)

# Dev tool: benchmarks the path tracer's BVH against an exhaustive search over the
# same primitives (build time, time per ray, tree depth). It reports timings rather
# than assertions, so it's not registered with CTest either — run the Release build.
add_executable(bvh_bench bvh_bench.cpp)
target_compile_definitions(bvh_bench PRIVATE ME_DEMO_MODEL="${CMAKE_SOURCE_DIR}/editor/assets/demo/models/dragon.obj")
target_link_libraries(bvh_bench PRIVATE engine raylib Jolt)

# Dev tool: renders a scene file headlessly through the path tracer, as Export to PNG
# does, and reports the time per sample (figures; CPU vs GPU timing). The GPU backend
# needs a GL 4.3 context, so it opens a hidden window and stays out of CTest.
add_executable(render_bench render_bench.cpp)
target_compile_definitions(render_bench PRIVATE ME_ENGINE_ASSETS="${CMAKE_SOURCE_DIR}/engine/assets")
target_link_libraries(render_bench PRIVATE engine raylib Jolt)

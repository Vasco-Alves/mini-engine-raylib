// Compiles the engine's shaders exactly like the runtime does — the raytracer
// compute shader (as RaytracerSystem::on_start) and the lighting and depth
// vertex/fragment pairs (as render::init) — and reports whether they link. Compute shaders need a
// GL 4.3 context, so this briefly opens a tiny window. Run from a directory that
// contains assets/shaders/.
//
// On a GLSL error, rlgl logs the compiler output (with line numbers) to stdout,
// which makes this a fast way to validate shader edits without driving the editor.

#include <raylib.h>
#include <rlgl.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

static std::string read_text(const char* path) {
	std::ifstream in(path);
	std::stringstream ss;
	ss << in.rdbuf();
	return ss.str();
}

int main() {
	SetTraceLogLevel(LOG_ALL);
	InitWindow(96, 96, "shader_check");

	bool ok = true;

	// --- Raytracer compute shader ---
	std::string comp = read_text("assets/shaders/raytracer.comp");
	if (comp.empty()) {
		printf("SHADER_CHECK_FAIL: could not read assets/shaders/raytracer.comp\n");
		ok = false;
	} else {
		unsigned int csId = rlLoadShader(comp.c_str(), RL_COMPUTE_SHADER);
		unsigned int prog = rlLoadShaderProgramCompute(csId);
		printf("SHADER_CHECK raytracer.comp: compiled_id=%u program_id=%u\n", csId, prog);
		if (prog == 0) ok = false;

		// ...and its two debug views builds, as RaytracerSystem::ensure_debug_program
		// makes them: the defines after the #version line.
		struct Build { const char* name; const char* defines; };
		const Build builds[] = {
			{ "DEBUG_VIEWS + DEBUG_CAMERA_RAY", "#define DEBUG_VIEWS\n#define DEBUG_CAMERA_RAY\n#line 2\n" },
			{ "DEBUG_VIEWS", "#define DEBUG_VIEWS\n#line 2\n" },
		};
		for (const Build& b : builds) {
			std::string debug = comp;
			const size_t eol = debug.find('\n');
			if (eol != std::string::npos) debug.insert(eol + 1, b.defines);
			unsigned int dbgCs = rlLoadShader(debug.c_str(), RL_COMPUTE_SHADER);
			unsigned int dbgProg = dbgCs != 0 ? rlLoadShaderProgramCompute(dbgCs) : 0;
			printf("SHADER_CHECK raytracer.comp (%s): compiled_id=%u program_id=%u\n", b.name, dbgCs, dbgProg);
			if (dbgProg == 0) ok = false;
		}
	}

	// --- Vertex/fragment pairs: the forward renderer (instanced, with shadow
	// sampling) and its shadow-map depth pass ---
	for (const char* name : { "lighting", "depth" }) {
		const std::string base = std::string("assets/shaders/") + name;
		std::string vs = read_text((base + ".vs").c_str());
		std::string fs = read_text((base + ".fs").c_str());
		if (vs.empty() || fs.empty()) {
			printf("SHADER_CHECK_FAIL: could not read %s.vs/.fs\n", base.c_str());
			ok = false;
			continue;
		}
		Shader shader = LoadShaderFromMemory(vs.c_str(), fs.c_str());
		// raylib falls back to the default shader when compilation/link fails.
		printf("SHADER_CHECK %s: program_id=%u (default=%u)\n", name, shader.id, rlGetShaderIdDefault());
		if (shader.id == 0 || shader.id == rlGetShaderIdDefault()) ok = false;
		else UnloadShader(shader);
	}

	printf(ok ? "SHADER_CHECK_OK\n" : "SHADER_CHECK_FAIL\n");

	CloseWindow();
	return ok ? 0 : 1;
}

#include "EditorInterface.h"
#include "EditorInterface_Internal.h"

#include "Editor/EditorState.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/World/WorldManager.h"
#include "Engine/World/Components/MeshComponent.h"
#include "Utility/ProcessRunner.h"
#include "Utility/Utility.h"

#include <IMGUI/imgui.h>
#include <spdlog/spdlog.h>

#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

// Windows.h defines these as macros and the project does not set NOMINMAX.
#undef max
#undef min

// ---------------------------------------------------------------------------
// Run Tool — one window that drives any Tools/*.py script from a form.
//
// Each tool is DATA (k_tools below): its script, a description, and its
// fields. A field maps to one command-line argument: positional when `flag` is
// empty, otherwise `--flag value` (or just `--flag` for a checkbox). The
// window draws the form, builds the argument list, runs the script with the
// portable Python (ToolsPython, ProcessRunner.h) in Binaries/ as the working
// directory, and streams its output. Adding a tool = adding an entry.
//
// Tools that rewrite a mesh in place name that field in `reloadField`; after a
// successful run the window offers to reload every entity using the mesh, so
// the change shows without reopening the scene.
// ---------------------------------------------------------------------------

namespace
{
	enum class FieldType
	{
		InFile,     // existing file: Browse + "From selection" when selectedMesh
		OutFile,    // file to write: Save dialog
		Folder,     // folder to write into (need not exist yet): folder dialog
		InFolder,   // existing folder: folder dialog, must exist
		Number,     // float or int as text; empty = omitted
		Text,       // free text; empty = omitted
		Words,      // space-separated list -> --flag a b c (nargs='*')
		Bool,       // checkbox: --flag when ticked
		Choice,     // one of `choices` -> --flag value
		FlagChoice, // one of `choices`, each option IS the argument (e.g. --gl / --dx / nothing)
		Vec3,       // three numbers -> --flag x y z
	};
	// Choice / FlagChoice options are '|'-separated; "Label=value" shows Label and
	// passes value (an empty value passes nothing), a bare option is both.

	struct FieldDef
	{
		const char* label;
		FieldType   type;
		const char* flag;           // "" = positional
		const char* def;            // initial value; Bool "1"/"0"; "{time}" expands to a timestamp
		const char* tooltip;
		const char* choices      = nullptr;
		bool        required     = false;
		bool        selectedMesh = false;   // InFile: offer the selected entity's mesh
		const char* filter       = nullptr; // file dialog filter; nullptr = .glb
	};

	struct ToolDef
	{
		const char*           id;
		const char*           group;        // submenu under Tools > Run Tool ("" = top level)
		const char*           menu;         // menu / combo label
		const char*           script;       // file in Tools/
		const char*           about;
		std::vector<FieldDef> fields;
		int                   reloadField  = -1;   // mesh edited in place by a successful run
		int                   outField     = -1;   // when set, the run wrote elsewhere: no reload
		int                   measureField = -1;   // when ticked, the run wrote nothing: no reload
	};

	// In-place edits copy the original here first, one folder per run so a
	// second run never overwrites the first backup. Relative to Binaries/.
	constexpr const char* k_backupDir = "../Tools/asset_backups/editor/{time}";

	const char* const k_meshFilter = "glTF Binary (*.glb)\0*.glb\0Any File\0*.*\0";
	const char* const k_pngFilter  = "PNG Image (*.png)\0*.png\0Any File\0*.*\0";
	const char* const k_csvFilter  = "CSV (*.csv)\0*.csv\0Any File\0*.*\0";

	const std::vector<ToolDef> k_tools =
	{
		{
			"validate_shaders", "", "Validate Shaders", "validate_shaders.py",
			"Compile every GLSL shader in content/shader with Khronos glslang, the reference "
			"compiler, which rejects what lenient drivers let through. glslang is downloaded "
			"into Tools/glslang on the first run.",
			{
				{ "Strict",  FieldType::Bool, "--strict",  "0", "Also fail on shaders that nothing uses." },
				{ "Verbose", FieldType::Bool, "--verbose", "0", "List the shaders that pass, not only the failures." },
			},
		},
		{
			"license_audit", "", "License Audit / Credits", "license_audit.py",
			"List the licence of every glTF asset and sound under content/ from the metadata "
			"its exporter left, and flag what blocks a commercial release (e.g. CC-BY-NC). "
			"Also flags signs of ripped game assets or someone else's IP (Tools/rip_watchlist.txt) "
			"and AI-generated models, and checks the provenance ledger Tools/asset_provenance.txt. "
			"Optionally writes the merged game credits, including Tools/credits_manual.txt.",
			{
				{ "List everything",    FieldType::Bool,    "--all",     "0", "Also list the files that are fine, and print the credits." },
				{ "Write credits file", FieldType::Bool,    "--credits", "0", "Write the merged credits to Binaries/ASSET_CREDITS.txt." },
				{ "Full risk report",   FieldType::Bool,    "--risk",    "0", "List weak rip signs and provenance gaps per source, not just the strong signs." },
				{ "Sketchfab snapshot", FieldType::FlagChoice, "",       "No", "Save a dated copy of each Sketchfab source page's metadata to Tools/provenance/. "
				  "Re-checking all spots pages removed since you downloaded (possible takedowns).",
				  "No=|New sources=--snapshot=new|Re-check all=--snapshot=all" },
				{ "Wayback capture",    FieldType::Bool,    "--wayback", "0", "Ask the Wayback Machine to archive each source page not yet archived. Slow (rate-limited)." },
				{ "Add ledger stubs",   FieldType::Bool,    "--ledger-stub", "0", "Append pre-filled entries to Tools/asset_provenance.txt for sources not in it yet." },
				{ "CSV report",         FieldType::OutFile, "--csv",     "",  "Also write every row to this CSV. Empty = none.", nullptr, false, false, k_csvFilter },
			},
		},
		{
			"monsters_to_glb", "Import", "Monster Pack Importer...", "monsters_to_glb.py",
			"Turn a monster pack folder (one SK_ skeletal mesh, Name@Clip.fbx animation exports "
			"and loose Unity-style PBR textures) into one textured GLB + .anim sidecar, through "
			"the portable Blender. Root-motion (_RM) clips are skipped unless kept.",
			{
				{ "Monster folder", FieldType::InFolder, "", "", "One monster's folder - or a root of monster folders with 'Every subfolder'.\nThe folder must be FLAT: the SK_ mesh, the @clip FBXs and the T_ textures side by\nside. The raw Unity layout (FBX Files/ + Textures/ subfolders) finds nothing.", nullptr, true },
				{ "Every subfolder",   FieldType::Bool,   "--all",  "0",    "Treat the folder as a root and convert each subfolder." },
				{ "Only",              FieldType::Text,   "--only", "",     "With 'Every subfolder': comma-separated folder names." },
				{ "Texture size",      FieldType::Choice, "--size", "1024", "Longest texture edge after resizing.", "512|1024|2048|4096" },
				{ "Scale",             FieldType::Number, "--scale", "1.0", "Uniform scale multiplier." },
				{ "Normalize scale",   FieldType::Bool,   "--normalize-scale", "0", "Divide out the armature's unit scale. Mixamo needs it; these\npacks usually do NOT (it makes them 100x too large)." },
				{ "Flip Y",            FieldType::Bool,   "--flip-y",     "0", "Rotate 180 degrees - use if the monster faces backwards in-engine." },
				{ "Flip normal green", FieldType::Bool,   "--flip-green", "0", "Invert the normal map green channel (DirectX -> OpenGL)." },
				{ "Keep _RM clips",    FieldType::Bool,   "--keep-rm",    "0", "Keep the root-motion clip variants (the engine moves NPCs in code)." },
				{ "Full clips",        FieldType::Bool,   "--full-clips", "0", "Keep the duplicate mesh in every clip GLB (slower)." },
				{ "Force",             FieldType::Bool,   "--force",      "0", "Rebuild outputs that already exist." },
				{ "Relabel only",      FieldType::Bool,   "--relabel",    "0", "Convert nothing: recompute loop flags and aliases in the existing .anim files." },
				{ "Re-flip green only", FieldType::Bool,  "--reflip-green", "0", "Convert nothing: flip the normal map green channel inside the existing GLBs." },
			},
		},
		{
			"render_weapon_icon", "Import", "Weapon Icon...", "render_weapon_icon.py",
			"Render a HUD icon from a weapon world-model .glb in profile (muzzle left), on a "
			"transparent background. Offline - no engine render pass.",
			{
				{ "World model", FieldType::InFile,  "", "", "The weapon's world-model .glb (barrel along Z).", nullptr, true, true },
				{ "Icon",        FieldType::OutFile, "", "", "The .png to write.", nullptr, true, false, k_pngFilter },
				{ "Size",        FieldType::Text,    "--size",  "256x128", "Width x height in pixels." },
				{ "Style",       FieldType::Choice,  "--style", "shaded",  "shaded = textured and lit; silhouette = flat fill.", "shaded|silhouette" },
				{ "Padding",     FieldType::Number,  "--pad",   "0.06",    "Margin as a fraction of the icon." },
				{ "Keep angle",  FieldType::Bool,    "--no-auto-orient", "0", "Use the mesh angle as authored instead of auto-orienting." },
			},
		},
		{
			"rescale_glb", "Mesh", "Rescale...", "rescale_glb.py",
			"Uniformly rescale a .glb by wrapping its scene in a scaled node. Vertices and "
			"textures are copied byte-for-byte; skinned and animated children keep working. "
			"Writes in place - the original is backed up first.",
			{
				{ "Factor", FieldType::Number, "", "1.0", "Uniform scale, e.g. 0.01 for centimetres -> metres.", nullptr, true },
				{ "Mesh",   FieldType::InFile, "", "",    "The .glb to rescale (rewritten in place).", nullptr, true, true },
				{ "Back up to",   FieldType::Folder, "--backup", k_backupDir, "The original is copied here before writing. Empty = no backup." },
				{ "Measure only", FieldType::Bool,   "--measure", "0", "Print the world-space size and write nothing." },
				{ "Force",        FieldType::Bool,   "--force",   "0", "Rescale even if this tool already rescaled the file." },
			},
			1, -1, 3,
		},
		{
			"reorient_glb", "Mesh", "Re-pivot / Turn...", "reorient_glb.py",
			"Move a static .glb's origin to a chosen point, turn it about +Y and rescale it, "
			"by wrapping its scene in one node. Run 'Measure only' first to see its extents "
			"and pick the pivot.",
			{
				{ "Mesh",  FieldType::InFile, "", "", "The .glb to re-pivot.", nullptr, true, true },
				{ "Pivot", FieldType::Vec3,   "--pivot", "0 0 0", "Point in the model's own (glTF) coordinates that becomes the new origin." },
				{ "Scale", FieldType::Number, "--scale", "1",     "Uniform scale applied with the move." },
				{ "Yaw",   FieldType::Number, "--yaw",   "0",     "Degrees about +Y (glTF space)." },
				{ "Write to",     FieldType::OutFile, "--out",     "",          "Write the result here. Empty = rewrite the input in place." },
				{ "Back up to",   FieldType::Folder,  "--backup",  k_backupDir, "The original is copied here before writing. Empty = no backup." },
				{ "Measure only", FieldType::Bool,    "--measure", "0",         "Print the extents and write nothing." },
				{ "Force",        FieldType::Bool,    "--force",   "0",         "Re-pivot even if this tool already wrapped the file." },
			},
			0, 4, 6,
		},
		{
			"split_glb", "Mesh", "Split Prop Pack...", "split_glb.py",
			"Split a multi-object prop pack .glb into one .glb per object, each centred on "
			"its own origin. Textures are shared between the outputs unless embedded.",
			{
				{ "Prop pack",     FieldType::InFile, "",        "",  "The pack .glb to split.", nullptr, true, true },
				{ "Output folder", FieldType::Folder, "--out",   "",  "Where the pieces go. Empty = next to the pack." },
				{ "Embed textures", FieldType::Bool,  "--embed", "0", "Give every piece its own copy of the textures." },
			},
		},
		{
			"merge_glb_parts", "Mesh", "Merge Parts...", "merge_glb_parts.py",
			"Merge a model's separate meshes into ONE, so it costs one draw call per pass "
			"instead of one per piece. All pieces must share one material and one skeleton "
			"(or none). The .parts sidecar is only needed by models that shatter into "
			"pieces (GoreManager::shatter).",
			{
				{ "Mesh",     FieldType::InFile,  "", "", "The .glb to merge.", nullptr, true, true },
				{ "Write to", FieldType::OutFile, "", "", "Write the result here. Empty = rewrite the input in place." },
				{ "Back up to",       FieldType::Folder, "--backup",   k_backupDir, "The original is copied here before writing. Empty = no backup." },
				{ "Skip .parts file", FieldType::Bool,   "--no-parts", "1",         "Untick for a model that shatters into its pieces." },
			},
			0, 1, -1,
		},
		{
			"prepare_weapon_glb", "Import", "Prepare Weapon GLB...", "prepare_weapon_glb.py",
			"Turn a marketplace weapon .glb (Sketchfab / Fab / TurboSquid) into an engine-ready "
			"prop: flattened to one node, rescaled, turned and re-pivoted about its grip, with "
			"its textures resized. Set Length OR Scale.",
			{
				{ "Source",   FieldType::InFile,  "", "", "The downloaded weapon .glb.", nullptr, true },
				{ "Output",   FieldType::OutFile, "", "", "Where the engine-ready .glb goes.", nullptr, true },
				{ "Length",   FieldType::Number, "--length",   "",      "Target size along the longest axis after rotation, in engine units." },
				{ "Scale",    FieldType::Number, "--scale",    "",      "Explicit uniform scale instead of Length." },
				{ "Origin",   FieldType::Text,   "--origin",   "0,0,0", "Point in SOURCE space (x,y,z) that becomes the origin - usually the grip." },
				{ "Rotate X", FieldType::Number, "--rotate-x", "0",     "Degrees." },
				{ "Rotate Y", FieldType::Number, "--rotate-y", "0",     "Degrees." },
				{ "Rotate Z", FieldType::Number, "--rotate-z", "0",     "Degrees." },
				{ "Texture size",  FieldType::Choice, "--texture-size",  "1024", "Longest texture edge.", "512|1024|2048|4096" },
				{ "Emissive size", FieldType::Number, "--emissive-size", "",     "Emissive texture edge. Empty = same as Texture size." },
				{ "JPEG quality",  FieldType::Number, "--jpeg-quality",  "92",   "Quality for the textures stored as JPEG (1-100)." },
				{ "Node name",     FieldType::Text,   "--name",          "",     "Name of the single output node. Empty = from the file name." },
			},
		},
		{
			"normal_to_height", "Texture", "Height from Normal...", "normal_to_height.py",
			"For every normal map in a folder (name ending Normal / NormalGL / NormalDX / Nrm), "
			"write <base>Height.png next to it for parallax occlusion mapping. The material "
			"library picks it up by suffix. The green-channel convention is detected unless forced.",
			{
				{ "Texture folder", FieldType::InFolder, "", "", "Folder holding the normal maps (not searched recursively).", nullptr, true },
				{ "Green channel",  FieldType::FlagChoice, "", "Auto-detect", "Normal map Y convention. Auto tries both and keeps the better fit.",
				  "Auto-detect=|OpenGL (+Y)=--gl|DirectX (-Y)=--dx" },
				{ "Detail (px)",    FieldType::Number, "--detail", "",    "High-pass: drop undulations wider than ~this many pixels. 0 = off. Empty = 1/4 of the width." },
				{ "Soften (px)",    FieldType::Number, "--soften", "3",   "Blur sigma at 2048 wide - bevels razor edges like mortar joints. 0 = off." },
				{ "Gamma",          FieldType::Number, "--gamma",  "1.0", "Reshape the height; below 1 lifts mid-tones." },
				{ "Overwrite",      FieldType::Bool,   "--force",  "0",   "Replace height maps that already exist." },
			},
		},
		{
			"sprite_alpha_from_luma", "Texture", "Sprite Alpha from Luma...", "sprite_alpha_from_luma.py",
			"Convert greyscale-on-black particle sprites into engine-ready RGBA (white RGB, "
			"luminance as alpha, clean border), resized. Files matching 'Solid' also get an "
			"opaque _solid.png for debris such as rocks.",
			{
				{ "Source folder", FieldType::InFolder, "", "", "Folder of greyscale .png/.jpg sprites.", nullptr, true },
				{ "Output folder", FieldType::Folder,   "", "", "Where the RGBA sprites go (created if missing).", nullptr, true },
				{ "Size",          FieldType::Number, "--size",       "512",  "Output edge in pixels." },
				{ "Black point",   FieldType::Number, "--black",      "",     "Luma at or below this is fully transparent (0-1). Empty = 1.5/255." },
				{ "Black (JPEG)",  FieldType::Number, "--black-jpg",  "",     "Black point for JPEG sources, higher for their noise. Empty = 4/255." },
				{ "Solid",         FieldType::Words,  "--solid",      "",     "Space-separated name fragments: matching files also get an opaque _solid.png." },
				{ "Solid knee",    FieldType::Number, "--solid-knee", "0.10", "Brightness above which the _solid mask is fully opaque." },
			},
		},
	};

	struct FieldState
	{
		char buf[512] = {};
		bool checked  = false;
		int  choice   = 0;
	};

	ProcessRunner                         s_proc;
	int                                   s_tool = 0;              // index into k_tools
	std::vector<std::vector<FieldState>>  s_state;                 // per tool, per field
	std::vector<std::string>              s_log;
	bool                                  s_scrollToBottom = false;
	int                                   s_runTool = -1;          // tool of the current/last run
	bool                                  s_lastOk = false;
	std::string                           s_lastResult;
	std::string                           s_reloadPath;            // mesh to offer a reload for
	std::string                           s_lastCommand;

	std::vector<std::string> splitChoices(const char* choices)
	{
		std::vector<std::string> out;
		if (!choices)
			return out;
		std::string cur;
		for (const char* c = choices; *c; ++c)
		{
			if (*c == '|') { out.push_back(cur); cur.clear(); }
			else cur += *c;
		}
		out.push_back(cur);
		return out;
	}

	// "Label=value" -> Label / value; a bare option is both.
	std::string optLabel(const std::string& opt)
	{
		const size_t eq = opt.find('=');
		return eq == std::string::npos ? opt : opt.substr(0, eq);
	}
	std::string optValue(const std::string& opt)
	{
		const size_t eq = opt.find('=');
		return eq == std::string::npos ? opt : opt.substr(eq + 1);
	}

	void setBuf(FieldState& st, const std::string& v)
	{
		strncpy(st.buf, v.c_str(), sizeof(st.buf) - 1);
		st.buf[sizeof(st.buf) - 1] = '\0';
	}

	void ensureState()
	{
		if (!s_state.empty())
			return;
		s_state.resize(k_tools.size());
		for (size_t t = 0; t < k_tools.size(); ++t)
		{
			s_state[t].resize(k_tools[t].fields.size());
			for (size_t f = 0; f < k_tools[t].fields.size(); ++f)
			{
				const FieldDef& def = k_tools[t].fields[f];
				FieldState&     st  = s_state[t][f];
				setBuf(st, def.def ? def.def : "");
				st.checked = def.def && def.def[0] == '1';
				const std::vector<std::string> opts = splitChoices(def.choices);
				for (size_t i = 0; i < opts.size(); ++i)
					if (def.def && optLabel(opts[i]) == def.def)
						st.choice = static_cast<int>(i);
			}
		}
	}

	std::string trim(const std::string& s)
	{
		size_t a = 0, b = s.size();
		while (a < b && isspace(static_cast<unsigned char>(s[a]))) ++a;
		while (b > a && isspace(static_cast<unsigned char>(s[b - 1]))) --b;
		return s.substr(a, b - a);
	}

	bool isNumber(const std::string& s)
	{
		if (s.empty())
			return false;
		char* end = nullptr;
		strtod(s.c_str(), &end);
		return end && *end == '\0';
	}

	std::vector<std::string> splitNumbers(const std::string& s)
	{
		std::vector<std::string> out;
		std::string cur;
		for (char c : s)
		{
			if (c == ' ' || c == ',' || c == '\t') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
			else cur += c;
		}
		if (!cur.empty())
			out.push_back(cur);
		return out;
	}

	std::string timestamp()
	{
		const std::time_t now = std::time(nullptr);
		std::tm tmv = {};
		localtime_s(&tmv, &now);
		char buf[32];
		strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tmv);
		return buf;
	}

	std::string expand(const std::string& v, const std::string& stamp)
	{
		std::string out = v;
		const size_t at = out.find("{time}");
		if (at != std::string::npos)
			out.replace(at, 6, stamp);
		return out;
	}

	// A comparable form of a mesh path: forward slashes, lower case, relative to
	// Binaries/ when it lies inside it (entities store "content/mesh/...").
	std::string normalizeMeshPath(std::string p)
	{
		std::replace(p.begin(), p.end(), '\\', '/');
		std::string exeDir = Utility::ExecutableDirectory();
		std::replace(exeDir.begin(), exeDir.end(), '\\', '/');
		auto lower = [](std::string s) { for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c))); return s; };
		p = lower(p);
		exeDir = lower(exeDir);
		if (!exeDir.empty() && p.compare(0, exeDir.size(), exeDir) == 0)
			p = p.substr(exeDir.size());
		while (p.compare(0, 2, "./") == 0)
			p = p.substr(2);
		return p;
	}

	// Field problems that block a run; empty = ready.
	std::string validate(const ToolDef& tool, const std::vector<FieldState>& st)
	{
		for (size_t f = 0; f < tool.fields.size(); ++f)
		{
			const FieldDef&   def = tool.fields[f];
			const std::string v   = trim(st[f].buf);
			switch (def.type)
			{
			case FieldType::Bool:
			case FieldType::Choice:
			case FieldType::FlagChoice:
				break;
			case FieldType::InFolder:
				if (def.required && v.empty()) return std::string(def.label) + " is required.";
				if (!v.empty())
				{
					const std::string full = (v.size() > 1 && v[1] == ':') ? v : Utility::ExecutableDirectory() + v;
					const DWORD attr = GetFileAttributesA(full.c_str());
					if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY))
						return std::string(def.label) + ": folder not found.";
				}
				break;
			case FieldType::Number:
				if (def.required && v.empty()) return std::string(def.label) + " is required.";
				if (!v.empty() && !isNumber(v)) return std::string(def.label) + " must be a number.";
				break;
			case FieldType::Vec3:
			{
				if (v.empty()) break;
				const std::vector<std::string> n = splitNumbers(v);
				if (n.size() != 3 || !isNumber(n[0]) || !isNumber(n[1]) || !isNumber(n[2]))
					return std::string(def.label) + " needs three numbers.";
				break;
			}
			case FieldType::InFile:
				if (def.required && v.empty()) return std::string(def.label) + " is required.";
				if (!v.empty())
				{
					// Relative paths are resolved from Binaries/, the tool's working directory.
					const std::string full = (v.size() > 1 && v[1] == ':') ? v : Utility::ExecutableDirectory() + v;
					if (GetFileAttributesA(full.c_str()) == INVALID_FILE_ATTRIBUTES)
						return std::string(def.label) + ": file not found.";
				}
				break;
			default:
				if (def.required && v.empty()) return std::string(def.label) + " is required.";
				break;
			}
		}
		return std::string();
	}

	std::vector<std::string> buildArgs(const ToolDef& tool, const std::vector<FieldState>& st, const std::string& stamp)
	{
		std::vector<std::string> args;
		args.push_back("-E");                 // ignore PYTHONPATH/PYTHONHOME from the machine
		args.push_back("-X");
		args.push_back("utf8");               // UTF-8 stdout regardless of console codepage
		args.push_back(ToolsPython::toolsDir() + tool.script);

		for (size_t f = 0; f < tool.fields.size(); ++f)
		{
			const FieldDef&   def        = tool.fields[f];
			const bool        positional = !def.flag || !def.flag[0];
			const std::string v          = expand(trim(st[f].buf), stamp);

			switch (def.type)
			{
			case FieldType::Bool:
				if (st[f].checked && !positional)
					args.push_back(def.flag);
				break;
			case FieldType::Choice:
			{
				const std::vector<std::string> opts = splitChoices(def.choices);
				if (st[f].choice >= 0 && st[f].choice < static_cast<int>(opts.size()))
				{
					if (!positional) args.push_back(def.flag);
					args.push_back(optValue(opts[st[f].choice]));
				}
				break;
			}
			case FieldType::FlagChoice:
			{
				// The option itself is the argument; an empty value passes nothing.
				const std::vector<std::string> opts = splitChoices(def.choices);
				if (st[f].choice >= 0 && st[f].choice < static_cast<int>(opts.size()))
				{
					const std::string val = optValue(opts[st[f].choice]);
					if (!val.empty())
						args.push_back(val);
				}
				break;
			}
			case FieldType::Words:
			{
				std::vector<std::string> words;
				std::string cur;
				for (char c : v)
				{
					if (isspace(static_cast<unsigned char>(c))) { if (!cur.empty()) words.push_back(cur); cur.clear(); }
					else cur += c;
				}
				if (!cur.empty())
					words.push_back(cur);
				if (words.empty()) break;
				if (!positional) args.push_back(def.flag);
				for (const std::string& w : words)
					args.push_back(w);
				break;
			}
			case FieldType::Vec3:
				if (v.empty()) break;
				if (!positional) args.push_back(def.flag);
				for (const std::string& n : splitNumbers(v))
					args.push_back(n);
				break;
			default:
				if (v.empty()) break;
				if (!positional) args.push_back(def.flag);
				args.push_back(v);
				break;
			}
		}
		return args;
	}

	std::string commandLine(const std::vector<std::string>& args)
	{
		std::string out = ToolsPython::pythonExe();
		for (const std::string& a : args)
			out += (a.find(' ') != std::string::npos) ? " \"" + a + "\"" : " " + a;
		return out;
	}

	std::string selectedEntityMesh()
	{
		const entityid id = g_sceneInteractor.getSelectedEntity();
		if (id >= _entity_null_value)
			return std::string();
		anax::Entity& e = WorldManager::Get()->managerSystem()->getEntityByID(id);
		if (!e.isValid() || !e.hasComponent<MeshComponent>())
			return std::string();
		return e.getComponent<MeshComponent>().mesh;
	}

	std::vector<anax::Entity> entitiesUsingMesh(const std::string& path)
	{
		std::vector<anax::Entity> out;
		const std::string want = normalizeMeshPath(path);
		for (auto& e : WorldManager::Get()->world()->getEntities())
			if (e.isValid() && e.hasComponent<MeshComponent>() &&
			    normalizeMeshPath(e.getComponent<MeshComponent>().mesh) == want)
				out.push_back(e);
		return out;
	}

	// Drop the cached copy so the next load reads the file again, then rebuild
	// every entity using it. Other holders (props, already-baked ragdolls) keep
	// their reference to the old mesh until the scene is reloaded.
	int reloadMesh(const std::string& path)
	{
		const std::string want = normalizeMeshPath(path);
		irr::scene::IMeshCache* cache = RenderManager::Get()->sceneManager()->getMeshCache();
		std::vector<irr::scene::IAnimatedMesh*> stale;
		for (irr::u32 i = 0; i < cache->getMeshCount(); ++i)
			if (normalizeMeshPath(cache->getMeshName(i).getPath().c_str()) == want)
				stale.push_back(cache->getMeshByIndex(i));
		for (irr::scene::IAnimatedMesh* m : stale)
			cache->removeMesh(m);

		std::vector<anax::Entity> users = entitiesUsingMesh(path);
		for (anax::Entity& e : users)
			WorldManager::Get()->renderSystem()->setMeshComponentData(e);

		spdlog::info("Run Tool: reloaded '{}' ({} cached cop{} dropped, {} entit{} rebuilt)",
		             path, stale.size(), stale.size() == 1 ? "y" : "ies", users.size(), users.size() == 1 ? "y" : "ies");
		return static_cast<int>(users.size());
	}

	void startRun()
	{
		const ToolDef&                 tool = k_tools[s_tool];
		const std::vector<FieldState>& st   = s_state[s_tool];
		const std::vector<std::string> args = buildArgs(tool, st, timestamp());

		s_log.clear();
		s_lastResult.clear();
		s_lastOk      = false;
		s_reloadPath.clear();
		s_runTool     = s_tool;
		s_lastCommand = commandLine(args);
		s_log.push_back("> " + s_lastCommand);

		if (!s_proc.start(ToolsPython::pythonExe(), args, Utility::ExecutableDirectory()))
		{
			s_lastResult = "Could not start: " + s_proc.lastError();
			s_log.push_back("ERROR: " + s_proc.lastError());
			spdlog::error("Run Tool '{}': {}", tool.id, s_lastResult);
		}
	}

	void drawField(const FieldDef& def, FieldState& st, int index)
	{
		ImGui::PushID(index);
		const float browseW = 80.0f;

		switch (def.type)
		{
		case FieldType::Bool:
			ImGui::Checkbox(def.label, &st.checked);
			break;

		case FieldType::Choice:
		case FieldType::FlagChoice:
		{
			const std::vector<std::string> opts = splitChoices(def.choices);
			const std::string current = opts.empty() ? std::string() : optLabel(opts[std::min<size_t>(st.choice, opts.size() - 1)]);
			ImGui::SetNextItemWidth(def.type == FieldType::FlagChoice ? 160.0f : 120.0f);
			if (ImGui::BeginCombo(def.label, current.c_str()))
			{
				for (size_t i = 0; i < opts.size(); ++i)
					if (ImGui::Selectable(optLabel(opts[i]).c_str(), static_cast<int>(i) == st.choice))
						st.choice = static_cast<int>(i);
				ImGui::EndCombo();
			}
			break;
		}

		case FieldType::Number:
			ImGui::SetNextItemWidth(120.0f);
			ImGui::InputText(def.label, st.buf, sizeof(st.buf), ImGuiInputTextFlags_CharsScientific);
			break;

		case FieldType::Vec3:
			ImGui::SetNextItemWidth(200.0f);
			ImGui::InputText(def.label, st.buf, sizeof(st.buf));
			break;

		case FieldType::Text:
		case FieldType::Words:
			ImGui::SetNextItemWidth(-140.0f);
			ImGui::InputText(def.label, st.buf, sizeof(st.buf));
			break;

		case FieldType::InFile:
		case FieldType::OutFile:
		case FieldType::Folder:
		case FieldType::InFolder:
		{
			const bool sel = def.type == FieldType::InFile && def.selectedMesh;
			ImGui::TextUnformatted(def.label);
			if (def.required)
			{
				ImGui::SameLine(0.0f, 2.0f);
				ImGui::TextDisabled("*");
			}
			ImGui::SetNextItemWidth(sel ? -(browseW * 2.0f + 16.0f) : -(browseW + 8.0f));
			ImGui::InputText("##path", st.buf, sizeof(st.buf));
			if (def.tooltip && def.tooltip[0])
				ImGui::SetItemTooltip("%s", def.tooltip);
			ImGui::SameLine();
			if (ImGui::Button("Browse...", ImVec2(browseW, 0.0f)))
			{
				std::string picked;
				const std::string start  = Utility::ExecutableDirectory() + "content";
				const char*       filter = def.filter ? def.filter : k_meshFilter;
				if (def.type == FieldType::Folder || def.type == FieldType::InFolder)
					picked = Utility::OpenFolderDialog(def.label, start.c_str());
				else if (def.type == FieldType::OutFile)
					picked = Utility::SaveFileDialog(filter, start.c_str());
				else
					picked = Utility::OpenFileDialog(filter, start.c_str());
				if (!picked.empty())
					setBuf(st, picked);
			}
			if (sel)
			{
				ImGui::SameLine();
				const std::string mesh = selectedEntityMesh();
				ImGui::BeginDisabled(mesh.empty());
				if (ImGui::Button("Selected", ImVec2(browseW, 0.0f)))
					setBuf(st, mesh);
				ImGui::EndDisabled();
				ImGui::SetItemTooltip(mesh.empty() ? "Select an entity with a mesh first."
				                                   : "Use the selected entity's mesh:\n%s", mesh.c_str());
			}
			ImGui::PopID();
			return;   // tooltip already attached to the input
		}
		}

		if (def.tooltip && def.tooltip[0])
			ImGui::SetItemTooltip("%s", def.tooltip);
		ImGui::PopID();
	}
}

// ---------------------------------------------------------------------------

void EditorInterface::show_run_tool(const char* id)
{
	ensureState();
	if (id)
		for (size_t t = 0; t < k_tools.size(); ++t)
			if (strcmp(k_tools[t].id, id) == 0 && !s_proc.isRunning())
				s_tool = static_cast<int>(t);
	m_windowData.draw_window_run_tool = true;
	ImGui::SetWindowFocus("Run Tool");
}

void EditorInterface::draw_menu_run_tool()
{
	if (!ImGui::BeginMenu("Run Tool"))
		return;

	if (ImGui::MenuItem("Run Tool..."))
		show_run_tool(nullptr);
	ImGui::SetItemTooltip("Run a Tools/*.py script from a form, with its output streamed here.");
	ImGui::Separator();

	// Top-level tools first, then one submenu per group, in table order.
	for (const ToolDef& t : k_tools)
		if (!t.group[0] && ImGui::MenuItem(t.menu))
			show_run_tool(t.id);

	std::vector<std::string> groups;
	for (const ToolDef& t : k_tools)
		if (t.group[0] && std::find(groups.begin(), groups.end(), t.group) == groups.end())
			groups.push_back(t.group);
	for (const std::string& g : groups)
	{
		if (!ImGui::BeginMenu(g.c_str()))
			continue;
		for (const ToolDef& t : k_tools)
			if (g == t.group && ImGui::MenuItem(t.menu))
				show_run_tool(t.id);
		ImGui::EndMenu();
	}

	ImGui::EndMenu();
}

void EditorInterface::draw_window_run_tool()
{
	ensureState();

	// Drain every frame, open or not, so the pipe never backs up.
	const bool wasRunning = s_proc.isRunning();
	{
		std::vector<std::string> fresh = s_proc.drainOutput();
		for (const std::string& line : fresh)
		{
			spdlog::info("[tool] {}", line);
			s_log.push_back(line);
		}
		if (s_log.size() > 5000)
			s_log.erase(s_log.begin(), s_log.begin() + (s_log.size() - 5000));
		if (!fresh.empty())
			s_scrollToBottom = true;
	}

	if (wasRunning && !s_proc.isRunning() && s_runTool >= 0)
	{
		const ToolDef&                 tool = k_tools[s_runTool];
		const std::vector<FieldState>& st   = s_state[s_runTool];
		if (s_proc.wasCancelled())
			s_lastResult = "Cancelled.";
		else if (s_proc.exitCode() == 0)
		{
			s_lastOk     = true;
			s_lastResult = "Finished.";
			const bool wroteElsewhere = tool.outField >= 0 && !trim(st[tool.outField].buf).empty();
			const bool measured       = tool.measureField >= 0 && st[tool.measureField].checked;
			if (tool.reloadField >= 0 && !wroteElsewhere && !measured)
				s_reloadPath = trim(st[tool.reloadField].buf);
		}
		else
			s_lastResult = "Failed (exit code " + std::to_string(s_proc.exitCode()) + ").";
		spdlog::info("Run Tool '{}': {}", tool.id, s_lastResult);
	}

	if (!m_windowData.draw_window_run_tool)
		return;

	ImGui::SetNextWindowSize(ImVec2(620.0f, 640.0f), ImGuiCond_FirstUseEver);
	if (!ImGui::Begin("Run Tool", &m_windowData.draw_window_run_tool))
	{
		ImGui::End();
		return;
	}

	const bool running = s_proc.isRunning();

	// ---- Tool picker ------------------------------------------------------
	ImGui::BeginDisabled(running);
	ImGui::SetNextItemWidth(-1.0f);
	{
		const ToolDef& cur = k_tools[s_tool];
		const std::string curLabel = cur.group[0] ? std::string(cur.group) + " > " + cur.menu : cur.menu;
		if (ImGui::BeginCombo("##tool", curLabel.c_str()))
		{
			for (size_t t = 0; t < k_tools.size(); ++t)
			{
				const std::string label = k_tools[t].group[0] ? std::string(k_tools[t].group) + " > " + k_tools[t].menu : k_tools[t].menu;
				if (ImGui::Selectable(label.c_str(), static_cast<int>(t) == s_tool))
					s_tool = static_cast<int>(t);
			}
			ImGui::EndCombo();
		}
	}
	ImGui::EndDisabled();

	const ToolDef&           tool = k_tools[s_tool];
	std::vector<FieldState>& st   = s_state[s_tool];

	ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
	ImGui::TextWrapped("%s", tool.about);
	ImGui::PopStyleColor();
	ImGui::TextDisabled("Tools/%s", tool.script);

	if (ToolsPython::isPortable())
		ImGui::TextColored(ImVec4(0.55f, 0.80f, 0.55f, 1.0f), "Python: portable (Tools/python)");
	else
	{
		ImGui::TextColored(ImVec4(0.95f, 0.70f, 0.35f, 1.0f), "Python: from PATH");
		ImGui::SetItemTooltip("Tools/python not found. Run Tools/setup_python.ps1 once for the\n"
		                      "portable copy with the pinned package versions.");
	}

	ImGui::Separator();

	// ---- Form -------------------------------------------------------------
	ImGui::BeginDisabled(running);
	for (size_t f = 0; f < tool.fields.size(); ++f)
		drawField(tool.fields[f], st[f], static_cast<int>(f));
	ImGui::EndDisabled();

	ImGui::Separator();

	// ---- Run / cancel / result -------------------------------------------
	const bool        scriptThere = GetFileAttributesA((ToolsPython::toolsDir() + tool.script).c_str()) != INVALID_FILE_ATTRIBUTES;
	const std::string problem     = scriptThere ? validate(tool, st) : std::string("Tools/") + tool.script + " not found.";

	ImGui::BeginDisabled(running || !problem.empty());
	if (ImGui::Button("Run", ImVec2(90.0f, 0.0f)))
		startRun();
	ImGui::EndDisabled();

	if (running)
	{
		ImGui::SameLine();
		if (ImGui::Button("Cancel", ImVec2(90.0f, 0.0f)))
			s_proc.cancel();
		ImGui::SameLine();
		if (s_proc.hasProgress())
		{
			char label[32];
			snprintf(label, sizeof(label), "%.0f%%", s_proc.progress() * 100.0f);
			ImGui::ProgressBar(s_proc.progress(), ImVec2(-1.0f, 0.0f), label);
		}
		else
		{
			const float t = static_cast<float>(ImGui::GetTime());
			const std::string stage = s_proc.stage();
			ImGui::ProgressBar(0.5f - 0.5f * cosf(t * 3.0f), ImVec2(-1.0f, 0.0f), stage.empty() ? "working..." : stage.c_str());
		}
	}
	else if (!problem.empty())
	{
		ImGui::SameLine();
		ImGui::TextColored(ImVec4(0.95f, 0.55f, 0.35f, 1.0f), "%s", problem.c_str());
	}
	else if (!s_lastResult.empty() && s_runTool >= 0)
	{
		ImGui::SameLine();
		ImGui::TextColored(s_lastOk ? ImVec4(0.45f, 0.85f, 0.50f, 1.0f) : ImVec4(0.95f, 0.45f, 0.45f, 1.0f),
		                   "%s: %s", k_tools[s_runTool].menu, s_lastResult.c_str());
	}

	if (!running && !s_reloadPath.empty())
	{
		const size_t users = entitiesUsingMesh(s_reloadPath).size();
		char label[96];
		snprintf(label, sizeof(label), "Reload %zu entit%s using this mesh", users, users == 1 ? "y" : "ies");
		ImGui::BeginDisabled(users == 0);
		if (ImGui::Button(label))
		{
			reloadMesh(s_reloadPath);
			s_reloadPath.clear();
		}
		ImGui::EndDisabled();
		ImGui::SetItemTooltip("Re-read %s from disk and rebuild the entities that use it.\n"
		                      "Props placed with it update when the scene is reopened.", s_reloadPath.c_str());
		ImGui::SameLine();
		if (ImGui::SmallButton("Dismiss"))
			s_reloadPath.clear();
	}

	// ---- Output -----------------------------------------------------------
	ImGui::Separator();
	ImGui::TextDisabled("Output");
	ImGui::SameLine();
	if (ImGui::SmallButton("Copy"))
	{
		std::string all;
		for (const std::string& l : s_log) { all += l; all += '\n'; }
		ImGui::SetClipboardText(all.c_str());
	}
	ImGui::SameLine();
	if (ImGui::SmallButton("Clear") && !running)
		s_log.clear();
	if (!s_lastCommand.empty())
	{
		ImGui::SameLine();
		if (ImGui::SmallButton("Copy command"))
			ImGui::SetClipboardText(s_lastCommand.c_str());
		ImGui::SetItemTooltip("%s", s_lastCommand.c_str());
	}

	// Word-wrapped to the pane width: tool output has long paths and sentences.
	ImGui::BeginChild("##tool_log", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders);
	ImGui::PushTextWrapPos(0.0f);   // 0 = wrap at the right edge of the child
	for (const std::string& line : s_log)
	{
		const bool err = line.find("ERROR") != std::string::npos || line.find("Error") != std::string::npos ||
		                 line.find("Traceback") != std::string::npos || line.find("FAIL") != std::string::npos;
		if (err) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.50f, 0.45f, 1.0f));
		ImGui::TextUnformatted(line.c_str());
		if (err) ImGui::PopStyleColor();
	}
	ImGui::PopTextWrapPos();
	if (s_scrollToBottom)
	{
		ImGui::SetScrollHereY(1.0f);
		s_scrollToBottom = false;
	}
	ImGui::EndChild();

	ImGui::End();
}

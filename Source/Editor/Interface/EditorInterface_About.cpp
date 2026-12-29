#include "EditorInterface.h"
#include "EditorInterface_Internal.h"

#include "Utility/EngineVersion.h"

#include <IMGUI/imgui.h>

#include <cctype>
#include <fstream>
#include <string>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <GL/gl.h>

namespace
{
	struct Library
	{
		const char* name;
		const char* purpose;
		const char* license;
	};

	// Mirrors the component list in Binaries/THIRD_PARTY_LICENSES.txt, which holds
	// the full license texts. Add a library to both.
	const Library LIBRARIES[] = {
		{ "Irrlicht (modified)", "Renderer and scene graph",  "zlib/libpng" },
		{ "NVIDIA PhysX 4.1",    "Physics",                   "BSD 3-Clause" },
		{ "Dear ImGui",          "Editor and in-game UI",     "MIT" },
		{ "AngelScript",         "Scripting",                 "zlib/libpng" },
		{ "anax",                "Entity component system",   "MIT" },
		{ "SoLoud",              "Sound",                     "zlib/libpng" },
		{ "SPARK",               "Particles",                 "zlib/libpng" },
		{ "Recast & Detour",     "Navigation",                "zlib/libpng" },
		{ "fastgltf",            "glTF import",               "MIT" },
		{ "simdjson",            "JSON parsing",              "Apache 2.0" },
		{ "Assimp",              "Model import",              "BSD 3-Clause" },
		{ "xatlas",              "Lightmap UVs",              "MIT" },
		{ "FreeType",            "Font rendering",            "FreeType License" },
		{ "cereal",              "Serialization",             "BSD 3-Clause" },
		{ "tinyxml2",            "XML",                       "zlib/libpng" },
		{ "spdlog",              "Logging",                   "MIT" },
		{ "GLM",                 "Math",                      "MIT" },
		{ "Boost",               "Filesystem and utilities",  "Boost 1.0" },
	};

	const char* const REPOSITORY_URL = "https://github.com/harddal/DRRS-ENGINE";

	// Binaries/ASSET_CREDITS.txt, written by Tools/license_audit.py --credits. Shown
	// as the file has it rather than from a list compiled in here, so new assets
	// only need the file regenerated. Unindented lines are section headings.
	const char* const ASSET_CREDITS_FILE = "ASSET_CREDITS.txt";

	struct Credit
	{
		std::string text;
		std::string detail; // the right-hand column of "Name      licence - link" lines
		std::string url;
	};

	struct CreditSection
	{
		std::string title;
		std::vector<Credit> credits;
	};

	// The UI font has no emoji, which would draw as a "missing character" box.
	// They are the four-byte UTF-8 characters.
	void removeEmoji(std::string& text)
	{
		for (size_t i = 0; i < text.size();)
		{
			if ((static_cast<unsigned char>(text[i]) & 0xF8) != 0xF0) { ++i; continue; }
			if (i > 0 && text[i - 1] == ' ') { text.erase(--i, 1); }
			text.erase(i, 4);
		}
	}

	std::vector<CreditSection> loadAssetCredits()
	{
		std::vector<CreditSection> sections;
		std::ifstream in(ASSET_CREDITS_FILE);
		std::string line;
		while (std::getline(in, line))
		{
			removeEmoji(line);
			while (!line.empty() && isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
			const size_t indent = line.find_first_not_of(' ');
			if (indent == std::string::npos || line[0] == '=') continue;
			if (indent == 0)
			{
				sections.push_back({ line, {} });
				continue;
			}
			if (sections.empty()) continue;
			std::vector<Credit>& credits = sections.back().credits;

			Credit credit;
			credit.text = line.substr(indent);

			const size_t http = credit.text.find("http");
			if (http != std::string::npos)
			{
				credit.url = credit.text.substr(http, credit.text.find_first_of(" )", http) - http);
				// A line that is only a link belongs to the credit above it.
				if (http == 0 && !credits.empty() && credits.back().url.empty())
				{
					credits.back().url = credit.url;
					continue;
				}
				if (http >= 3 && credit.text.compare(http - 3, 3, " - ") == 0) credit.text.erase(http - 3);
			}

			const size_t gap = credit.text.find("  ");
			if (gap != std::string::npos)
			{
				credit.detail = credit.text.substr(credit.text.find_first_not_of(' ', gap));
				credit.text.erase(gap);
			}
			credits.push_back(credit);
		}

		// The file's own title has nothing under it.
		std::vector<CreditSection> filled;
		for (CreditSection& section : sections)
			if (!section.credits.empty()) filled.push_back(std::move(section));
		return filled;
	}

	std::string glString(GLenum name)
	{
		const GLubyte* text = glGetString(name);
		return text ? reinterpret_cast<const char*>(text) : "unknown";
	}

	void openExternal(const char* target)
	{
		ShellExecuteA(nullptr, "open", target, nullptr, nullptr, SW_SHOWNORMAL);
	}

	void infoRow(const char* label, const std::string& value)
	{
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextDisabled("%s", label);
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(value.c_str());
	}

	void drawAssetCredits(const ImVec2& page, bool reload)
	{
		static std::vector<CreditSection> s_sections;
		static bool s_loaded = false;
		static ImGuiTextFilter s_filter;
		if (reload || !s_loaded)
		{
			s_sections = loadAssetCredits();
			s_loaded = true;
		}

		const float buttonWidth = ImGui::CalcTextSize("Open file").x + ImGui::GetStyle().FramePadding.x * 2.0f;
		ImGui::SetNextItemWidth(page.x - buttonWidth - ImGui::GetStyle().ItemSpacing.x);
		if (ImGui::InputTextWithHint("##about_asset_filter", "Filter by asset, author or licence...",
			s_filter.InputBuf, IM_ARRAYSIZE(s_filter.InputBuf)))
			s_filter.Build();
		ImGui::SameLine();
		if (ImGui::Button("Open file")) { openExternal(ASSET_CREDITS_FILE); }

		const ImVec2 size(page.x, page.y - ImGui::GetFrameHeightWithSpacing());
		if (ImGui::BeginChild("##about_assets", size, ImGuiChildFlags_Borders))
		{
			if (s_sections.empty()) { ImGui::TextWrapped("%s was not found next to Engine.exe.", ASSET_CREDITS_FILE); }

			ImGui::PushTextWrapPos(0.0f);
			bool any = false;
			for (const CreditSection& section : s_sections)
			{
				bool headed = false;
				for (const Credit& credit : section.credits)
				{
					const std::string whole = credit.text + " " + credit.detail;
					if (!s_filter.PassFilter(whole.c_str())) continue;
					if (!headed)
					{
						ImGui::SeparatorText(section.title.c_str());
						headed = any = true;
					}

					ImGui::BeginGroup();
					ImGui::TextUnformatted(credit.text.c_str());
					if (!credit.detail.empty())
					{
						ImGui::SameLine();
						ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
						ImGui::TextUnformatted(credit.detail.c_str());
						ImGui::PopStyleColor();
					}
					ImGui::EndGroup();

					if (credit.url.empty() || !ImGui::IsItemHovered()) continue;
					ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
					ImGui::GetWindowDrawList()->AddLine(
						ImVec2(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y), ImGui::GetItemRectMax(),
						ImGui::GetColorU32(ImGuiCol_CheckMark));
					ImGui::SetTooltip("%s", credit.url.c_str());
					// The links come from a text file: never hand the shell anything but a web page.
					if (ImGui::IsItemClicked() && credit.url.compare(0, 4, "http") == 0) { openExternal(credit.url.c_str()); }
				}
			}
			if (!any && !s_sections.empty()) { ImGui::TextDisabled("Nothing matches the filter."); }
			ImGui::PopTextWrapPos();
		}
		ImGui::EndChild();
	}
}

void EditorInterface::draw_window_help_about()
{
	if (!m_windowData.draw_window_help_about) { return; }

	ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

	if (ImGui::Begin("About", &m_windowData.draw_window_help_about,
		ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings))
	{
		const bool appearing = ImGui::IsWindowAppearing();

		// Sizes in font heights, so the window follows the DPI scale.
		const float em    = ImGui::GetFontSize();
		const float width = em * 32.0f;

		ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 2.0f);
		ImGui::TextUnformatted("DRRS Engine");
		ImGui::PopFont();

		ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.25f);
		ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "Version %s", EngineVersion::number());
		ImGui::PopFont();

		ImGui::TextDisabled("Created by Dallas Hardwicke");
		ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();

		static const std::string s_gpu    = glString(GL_RENDERER);
		static const std::string s_opengl = glString(GL_VERSION);

		if (ImGui::BeginTable("##about_build", 2, ImGuiTableFlags_None, ImVec2(width, 0.0f)))
		{
			ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthFixed, em * 6.0f);
			ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);

			infoRow("Commit", std::string(EngineVersion::commit()) + "  (" + EngineVersion::commitDate() + ")");
			infoRow("Branch", EngineVersion::branch());
			infoRow("Build", EngineVersion::configuration());
			infoRow("Built on", EngineVersion::buildTime());
			infoRow("Graphics", s_gpu);
			infoRow("OpenGL", s_opengl);
			ImGui::EndTable();
		}

		if (EngineVersion::modified())
		{
			ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
				"+  Built with changes that were not committed yet");
		}

		ImGui::Spacing();
		if (ImGui::Button("Copy version info"))
		{
			const std::string info = "DRRS Engine " + EngineVersion::summary()
				+ "\nGraphics: " + s_gpu + "\nOpenGL: " + s_opengl;
			ImGui::SetClipboardText(info.c_str());
		}
		ImGui::SameLine();
		if (ImGui::Button("GitHub")) { openExternal(REPOSITORY_URL); }
		ImGui::SetItemTooltip("%s", REPOSITORY_URL);

		ImGui::Spacing();
		if (ImGui::BeginTabBar("##about_tabs"))
		{
			// All tabs use the same fixed box, so switching does not resize the window.
			const ImVec2 page(width, em * 15.0f);

			if (ImGui::BeginTabItem("Libraries"))
			{
				if (ImGui::BeginTable("##about_libraries", 3,
					ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersOuter, page))
				{
					ImGui::TableSetupScrollFreeze(0, 1);
					ImGui::TableSetupColumn("Library");
					ImGui::TableSetupColumn("Used for");
					ImGui::TableSetupColumn("License");
					ImGui::TableHeadersRow();
					for (const Library& library : LIBRARIES)
					{
						ImGui::TableNextRow();
						ImGui::TableNextColumn();
						ImGui::TextUnformatted(library.name);
						ImGui::TableNextColumn();
						ImGui::TextUnformatted(library.purpose);
						ImGui::TableNextColumn();
						ImGui::TextDisabled("%s", library.license);
					}
					ImGui::EndTable();
				}
				ImGui::EndTabItem();
			}

			// Reread each time the window opens, so a regenerated file shows up.
			static bool s_reloadCredits = true;
			s_reloadCredits |= appearing;
			if (ImGui::BeginTabItem("Assets"))
			{
				drawAssetCredits(page, s_reloadCredits);
				s_reloadCredits = false;
				ImGui::EndTabItem();
			}

			if (ImGui::BeginTabItem("Legal"))
			{
				if (ImGui::BeginChild("##about_legal", page, ImGuiChildFlags_Borders))
				{
					ImGui::PushTextWrapPos(0.0f);
					ImGui::TextUnformatted(
						"The engine's own source code is released into the public domain under the Unlicense.");
					ImGui::Spacing();
					ImGui::TextUnformatted(
						"Third-party libraries, models, textures and sounds are not part of that. Each one "
						"stays the property of its owner, under its own license.");
					ImGui::Spacing();
					// Acknowledgements the Irrlicht and FreeType licenses ask for.
					ImGui::TextUnformatted(
						"This software is based in part on the work of the Independent JPEG Group. It also "
						"includes code from zlib, libpng and aesGladman, by way of the Irrlicht Engine.");
					ImGui::Spacing();
					ImGui::TextUnformatted(
						"Portions of this software are copyright The FreeType Project (www.freetype.org). "
						"All rights reserved.");
					ImGui::PopTextWrapPos();
					ImGui::Spacing();

					// Ships next to Engine.exe, which is the working directory.
					if (ImGui::Button("Library licenses")) { openExternal("THIRD_PARTY_LICENSES.txt"); }
				}
				ImGui::EndChild();
				ImGui::EndTabItem();
			}
			ImGui::EndTabBar();
		}
	}
	ImGui::End();
}

#pragma once

#include <string>

// Which build of the engine this is, e.g. "0.4.77+".
//
//   0.4   the VERSION file in the repo root, bumped by hand at milestones
//   77    number of commits, so a higher number is a newer build
//   +     built with uncommitted changes to tracked files
//
// Stamped in at build time by stamp_version.ps1, so it describes the .exe and not
// the folder it happens to sit in: pulling without rebuilding keeps the old
// number. Without git at build time it reads "0.4.unknown".
namespace EngineVersion
{
	const char* number();        // "0.4.77+"
	const char* commit();        // "fdd6be5f0"
	const char* commitDate();    // "2026-12-27"
	const char* branch();        // "main"
	const char* configuration(); // "RelWithDebInfo x64"
	bool        modified();

	// Local time the .exe was linked, "YYYY-MM-DD HH:MM".
	const std::string& buildTime();

	// Everything above on one line, for logs and bug reports.
	std::string summary();
}

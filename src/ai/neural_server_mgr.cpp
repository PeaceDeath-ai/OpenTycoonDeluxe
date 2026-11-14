/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file neural_server_mgr.cpp Implementation of embedded Neural Host process manager. */

#include "../stdafx.h"
#include "neural_server_mgr.h"
#include "../debug.h"
#include <windows.h>
#include <filesystem>

namespace fs = std::filesystem;

/* static */ NeuralServerManager &NeuralServerManager::GetInstance()
{
	static NeuralServerManager instance;
	return instance;
}

NeuralServerManager::~NeuralServerManager()
{
	this->StopServer();
}

/** Search a relative path in the working directory and up to two parent directories. */
static std::string FindAsset(const std::string &relative)
{
	const char *prefixes[] = { "", "../", "../../" };
	for (const char *prefix : prefixes) {
		std::string candidate = std::string(prefix) + relative;
		std::error_code ec;
		if (fs::exists(candidate, ec)) return fs::absolute(candidate).string();
	}
	return {};
}

/** @return Absolute path to the first .gguf model found in ai_models, or an empty string. */
static std::string FindModelFile()
{
	const char *roots[] = { "ai_models", "../ai_models", "../../ai_models" };
	for (const char *root : roots) {
		std::error_code ec;
		if (!fs::is_directory(root, ec)) continue;
		for (const auto &entry : fs::directory_iterator(root, ec)) {
			if (entry.is_regular_file() && entry.path().extension() == ".gguf") {
				return fs::absolute(entry.path()).string();
			}
		}
	}
	return {};
}

/** @return True if a native llama.cpp server binary is available. */
static std::string FindLlamaServer()
{
	return FindAsset("ai_models/llama-server.exe");
}

/** @return True if the bundled Python neural host script is available. */
static std::string FindPythonHost()
{
	std::string script = FindAsset("tools/neural_host.py");
	if (script.empty()) script = FindAsset("../tools/neural_host.py");
	return script;
}

std::string NeuralServerManager::GetEngineDescription() const
{
	const std::string llama = FindLlamaServer();
	const std::string model = FindModelFile();
	if (!llama.empty() && !model.empty()) {
		return "llama.cpp + " + fs::path(model).filename().string();
	}
	if (!FindPythonHost().empty()) return "Python neural host (embedded C++ engine)";
	return "Embedded C++ heuristic engine";
}

bool NeuralServerManager::StartServer(uint16_t port)
{
	if (this->IsServerRunning()) return true;

	this->server_port = port;

	const std::string llama = FindLlamaServer();
	const std::string model = FindModelFile();
	const std::string python_host = FindPythonHost();

	if (python_host.empty()) {
		Debug(Facility::Script, Severity::Warning, "Neural Server Manager: tools/neural_host.py is missing");
		return false;
	}

	std::string args = "\"" + python_host + "\" " + std::to_string(port);
	if (!llama.empty() && !model.empty()) {
		args += " --llama-server \"" + llama + "\" --model \"" + model + "\"";
	}

	const char *interpreters[] = { "python.exe", "python3.exe", "py.exe" };
	for (const char *interp : interpreters) {
		std::string command = std::string(interp) + " " + args;

		STARTUPINFOA si = {};
		si.cb = sizeof(si);
		si.dwFlags = STARTF_USESHOWWINDOW;
		si.wShowWindow = SW_HIDE;

		PROCESS_INFORMATION pi = {};
		std::vector<char> mutable_cmd(command.begin(), command.end());
		mutable_cmd.push_back('\0');

		if (CreateProcessA(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
				nullptr, nullptr, &si, &pi)) {
			this->process_handle = pi.hProcess;
			this->process_id = pi.dwProcessId;
			CloseHandle(pi.hThread);
			Debug(Facility::Script, Severity::Notice, "Neural Server Manager: spawned neural host PID {} on port {} ({})",
				this->process_id, port, !llama.empty() && !model.empty() ? "llama.cpp backend" : "embedded backend");
			return true;
		}
	}

	Debug(Facility::Script, Severity::Warning, "Neural Server Manager: failed to spawn neural host (no Python interpreter)");
	return false;
}

void NeuralServerManager::StopServer()
{
	if (this->process_handle != nullptr) {
		TerminateProcess(static_cast<HANDLE>(this->process_handle), 0);
		CloseHandle(static_cast<HANDLE>(this->process_handle));
		this->process_handle = nullptr;
		Debug(Facility::Script, Severity::Notice, "Neural Server Manager: stopped host PID {}", this->process_id);
		this->process_id = 0;
	}
}

bool NeuralServerManager::IsServerRunning()
{
	if (this->process_handle == nullptr) return false;

	DWORD exit_code = 0;
	if (GetExitCodeProcess(static_cast<HANDLE>(this->process_handle), &exit_code) && exit_code == STILL_ACTIVE) {
		return true;
	}

	this->StopServer();
	return false;
}

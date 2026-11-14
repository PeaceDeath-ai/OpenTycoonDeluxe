/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file neural_server_mgr.h Embedded Neural Host server process lifecycle manager. */

#ifndef NEURAL_SERVER_MGR_H
#define NEURAL_SERVER_MGR_H

#include <string>
#include <cstdint>

/** Manages the background local neural host inference server process directly from the game. */
class NeuralServerManager {
public:
	static NeuralServerManager &GetInstance();

	~NeuralServerManager();

	/**
	 * Launches the background neural host server process without showing any console window.
	 * Prefers a native llama.cpp server with a local GGUF model, falls back to the bundled
	 * Python neural host which serves the built-in C++ planning engine over HTTP.
	 * @param port Network port to listen on (default: 8085).
	 * @return True if a host process was spawned successfully.
	 */
	bool StartServer(uint16_t port = 8085);

	/**
	 * Gracefully stops and terminates the background server process.
	 */
	void StopServer();

	/**
	 * Checks if the neural inference server process is actively running.
	 */
	bool IsServerRunning();

	/** @return Current server port. */
	uint16_t GetPort() const { return this->server_port; }

	/** @return Human readable description of the engine that would serve requests. */
	std::string GetEngineDescription() const;

private:
	NeuralServerManager() = default;

	void *process_handle = nullptr;
	uint32_t process_id = 0;
	uint16_t server_port = 8085;
};

#endif /* NEURAL_SERVER_MGR_H */

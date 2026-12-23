// Starts and stops the real front binary, for the tests that dial it.

#pragma once

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

using FrontEnv = std::vector<std::pair<const char*, const char*>>;

// A running front process and the port it bound.
struct Front {
  pid_t pid = -1;
  int port = 0;
  int out_fd = -1;
};

// Launches the front binary on an ephemeral port with extra environment and
// reads its listening line for the bound port. The port stays 0 when the front
// did not start.
inline Front LaunchFront(const char* binary, const FrontEnv& env) {
  Front front;
  int out_pipe[2];
  if (pipe(out_pipe) != 0) {
    std::perror("pipe");
    return front;
  }
  front.pid = fork();
  if (front.pid == 0) {
    dup2(out_pipe[1], STDOUT_FILENO);
    close(out_pipe[0]);
    close(out_pipe[1]);
    setenv("GRPC_PDFIUM_PORT", "0", 1);
    for (const auto& [name, value] : env) setenv(name, value, 1);
    execl(binary, binary, static_cast<char*>(nullptr));
    std::perror("execl front");
    _exit(127);
  }
  close(out_pipe[1]);
  front.out_fd = out_pipe[0];
  std::string line;
  char c = 0;
  while (read(front.out_fd, &c, 1) == 1 && c != '\n') line.push_back(c);
  const char* marker = "listening on 0.0.0.0:";
  size_t pos = line.find(marker);
  if (pos != std::string::npos) {
    front.port = std::atoi(line.c_str() + pos + std::strlen(marker));
  }
  return front;
}

// Does nothing for a front that did not start: kill(-1) would signal every
// process of the user.
inline void StopFront(Front* front) {
  if (front->pid <= 0) return;
  kill(front->pid, SIGTERM);
  // The front owns worker children; give it a moment, then make sure it is
  // gone either way.
  int status = 0;
  if (waitpid(front->pid, &status, WNOHANG) == 0) {
    sleep(1);
    if (waitpid(front->pid, &status, WNOHANG) == 0) {
      kill(front->pid, SIGKILL);
      waitpid(front->pid, &status, 0);
    }
  }
  close(front->out_fd);
  *front = Front{};
}

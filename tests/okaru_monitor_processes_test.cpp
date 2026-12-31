// OKARU: lectura de /proc, orden, filtro y señales de okaru-monitor.
#include "apps/monitor/processes.h"

#include <algorithm>
#include <csignal>
#include <filesystem>
#include <format>
#include <fstream>
#include <print>
#include <sys/wait.h>
#include <unistd.h>

using namespace okaru::monitor;

namespace {
  int failures = 0;

  void expect(bool condition, const char* message) {
    if (!condition) {
      std::println(stderr, "okaru_monitor_processes_test: {}", message);
      ++failures;
    }
  }

  std::string stat(int pid, const char* name, int parent, int ticks, int start, unsigned flags = 0) {
    return std::format(
        "{} ({}) S {} 1 1 0 -1 {} 0 0 0 0 {} 0 0 0 20 0 7 0 {} 0 0\n", pid, name, parent, flags, ticks, start
    );
  }

  void write(const std::filesystem::path& path, const std::string& text) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path) << text;
  }

  void testParse() {
    const auto p = parseStat(stat(42, "a) (b c", 7, 30, 900));
    expect(p && p->pid == 42 && p->name == "a) (b c" && p->parent == 7, "a name with spaces and parentheses");
    expect(p && p->ticks == 30 && p->threads == 7 && p->start == 900 && p->state == 'S', "fields of stat");
    expect(!parseStat("") && !parseStat("42 (x) S 1"), "a truncated line is not a process");
  }

  void testReader() {
    const auto proc = std::filesystem::temp_directory_path() / std::format("okaru-monitor-test-{}", ::getpid());
    write(proc / "stat", "cpu 100 0 0 900 0 0 0 0 0 0\n");
    write(proc / "10/stat", stat(10, "a-very-long-nam", 1, 50, 5));
    write(proc / "10/cmdline", std::string("/usr/bin/a-very-long-name\0--flag\0", 33));
    write(proc / "10/statm", "900 300 100 0 0 0 0\n");
    write(proc / "11/stat", stat(11, "kworker", 2, 50, 5, 0x00200000U));
    ProcessReader reader;
    auto list = reader.read(proc);
    expect(list.size() == 1, "kernel threads are left out");
    expect(list[0].name == "a-very-long-name", "the full name comes from the executable");
    expect(list[0].command == "/usr/bin/a-very-long-name --flag", "the command line keeps its arguments");
    expect(list[0].memory == 200U * static_cast<unsigned>(::sysconf(_SC_PAGESIZE)), "memory leaves out shared pages");
    expect(list[0].cpu == 0.0, "no CPU usage on the first read");

    write(proc / "stat", "cpu 200 0 0 1000 0 0 0 0 0 0\n");
    write(proc / "10/stat", stat(10, "a-very-long-nam", 1, 100, 5));
    expect(reader.read(proc)[0].cpu == 25.0, "CPU usage between two reads");

    write(proc / "stat", "cpu 300 0 0 1100 0 0 0 0 0 0\n");
    write(proc / "10/stat", stat(10, "other", 1, 190, 77));
    list = reader.read(proc);
    expect(list[0].cpu == 0.0 && list[0].name == "other", "a reused pid starts from zero");
    std::filesystem::remove_all(proc);
  }

  void testSortAndFilter() {
    std::vector<Process> list{
        {.pid = 3, .name = "beta", .command = "beta --x", .user = "root", .memory = 5, .cpu = 1.0},
        {.pid = 1, .name = "Alpha", .command = "/opt/alpha", .user = "ana", .memory = 9, .cpu = 1.0},
        {.pid = 2, .name = "gamma", .command = "gamma", .user = "ana", .memory = 1, .cpu = 7.0},
    };
    const auto order = [&](Column column, bool descending) {
      sortProcesses(list, column, descending);
      return std::format("{}{}{}", list[0].pid, list[1].pid, list[2].pid);
    };
    expect(order(Column::Cpu, true) == "213", "by CPU, ties by pid");
    expect(order(Column::Name, false) == "132", "by name without case");
    expect(order(Column::Memory, true) == "132", "by memory");
    expect(matches(list[0], "ALPHA ana") && !matches(list[0], "alpha root"), "every word has to match");
    expect(matches(list[0], "") && matches(list[1], "--x"), "an empty search and the command line");
    expect(critical({.pid = 1}) && critical({.pid = 9, .name = "Hyprland"}) && !critical(list[1]), "critical ones");
  }

  void testSignals() {
    const pid_t child = ::fork();
    if (child == 0) {
      ::pause();
      ::_exit(0);
    }
    ProcessReader reader;
    const auto list = reader.read();
    const auto it = std::ranges::find(list, child, &Process::pid);
    expect(it != list.end() && it->uid == ::getuid(), "a real process shows up with its owner");
    if (it == list.end()) {
      ::kill(child, SIGKILL);
      ::waitpid(child, nullptr, 0);
      return;
    }
    Process impostor = *it;
    ++impostor.start;
    expect(sendSignal(impostor, SIGKILL) == SignalResult::Gone && alive(*it), "never signals whoever reused the pid");
    expect(sendSignal(*it, SIGTERM) == SignalResult::Sent, "terminates its own process");
    int status = 0;
    ::waitpid(child, &status, 0);
    expect(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM, "the signal arrives");
    expect(!alive(*it) && sendSignal(*it, SIGKILL) == SignalResult::Gone, "a finished process is gone");
    if (::getuid() != 0) {
      const auto init = std::ranges::find(list, 1, &Process::pid);
      // Señal 0: solo comprueba el permiso.
      expect(
          init == list.end() || sendSignal(*init, 0) != SignalResult::Sent, "another user's process needs permission"
      );
    }
  }
} // namespace

int main() {
  testParse();
  testReader();
  testSortAndFilter();
  testSignals();
  return failures == 0 ? 0 : 1;
}

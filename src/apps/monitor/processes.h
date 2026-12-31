#pragma once

// OKARU: los procesos del sistema (/proc), su orden y filtro, y las señales para terminarlos o matarlos.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <unordered_map>
#include <vector>

namespace okaru::monitor {

  struct Process {
    int pid = 0;
    int parent = 0;
    // Tics desde el arranque en que empezó: junto con el pid identifica al proceso (los pid se reutilizan).
    std::uint64_t start = 0;
    std::string name;
    std::string command; // línea de órdenes completa; vacía si no se puede leer
    uid_t uid = 0;
    std::string user;
    char state = '?';
    int threads = 0;
    std::uint64_t memory = 0; // bytes propios (residente sin lo compartido)
    double cpu = 0.0;         // % del equipo entero, como la tarjeta de CPU
    std::uint64_t ticks = 0;  // CPU usada desde que empezó
    bool kernel = false;      // hilo del núcleo: no se puede terminar
  };

  // Una línea de /proc/<pid>/stat. El nombre puede llevar espacios y paréntesis.
  [[nodiscard]] std::optional<Process> parseStat(std::string_view line);

  // Lee /proc cada vez que se llama; el % de CPU sale de comparar con la lectura anterior (0 en la primera).
  class ProcessReader {
  public:
    [[nodiscard]] std::vector<Process> read(const std::filesystem::path& proc = "/proc");

  private:
    struct Known {
      std::uint64_t start = 0;
      std::uint64_t ticks = 0;
      std::string comm;
      std::string name;
      std::string command;
    };
    [[nodiscard]] const std::string& userName(uid_t uid);

    std::unordered_map<int, Known> m_known;
    std::unordered_map<uid_t, std::string> m_users;
    std::uint64_t m_total = 0;
  };

  enum class Column : std::uint8_t { Name, User, Cpu, Memory, Pid };

  void sortProcesses(std::vector<Process>& processes, Column column, bool descending);
  // Todas las palabras de `query` en el nombre, la orden, el usuario o el pid, sin distinguir mayúsculas.
  [[nodiscard]] bool matches(const Process& process, std::string_view query);
  // Cerrarlo se lleva la sesión o el sistema: init, el compositor, la shell, el bus…
  [[nodiscard]] bool critical(const Process& process);
  [[nodiscard]] std::optional<std::chrono::seconds> runningTime(const Process& process);

  enum class SignalResult : std::uint8_t { Sent, Gone, NotPermitted, Failed };
  // Solo si el pid sigue siendo el mismo proceso.
  [[nodiscard]] SignalResult sendSignal(const Process& process, int signal);
  [[nodiscard]] bool alive(const Process& process);

} // namespace okaru::monitor

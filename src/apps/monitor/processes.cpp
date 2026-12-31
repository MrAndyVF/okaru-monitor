#include "apps/monitor/processes.h"

#include "system/cpu_stat.h"
#include "system/distro_info.h"
#include "util/string_utils.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <csignal>
#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>

namespace okaru::monitor {

  namespace {

    namespace fs = std::filesystem;

    template <typename T> T number(std::string_view text) {
      T value{};
      std::from_chars(text.data(), text.data() + text.size(), value);
      return value;
    }

    std::vector<std::string_view> words(std::string_view text) {
      std::vector<std::string_view> out;
      while (true) {
        const auto begin = text.find_first_not_of(" \n");
        if (begin == std::string_view::npos) {
          return out;
        }
        const auto end = text.find_first_of(" \n", begin);
        out.push_back(text.substr(begin, end - begin));
        if (end == std::string_view::npos) {
          return out;
        }
        text.remove_prefix(end);
      }
    }

    // Los de /proc no dicen su tamaño: se leen hasta el final.
    std::string read(const fs::path& path) {
      std::string out;
      const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
      if (fd < 0) {
        return out;
      }
      std::array<char, 4096> buffer{};
      for (ssize_t n = 0; (n = ::read(fd, buffer.data(), buffer.size())) > 0;) {
        out.append(buffer.data(), static_cast<std::size_t>(n));
      }
      ::close(fd);
      return out;
    }

    // El núcleo corta el nombre a 15 letras: si el ejecutable empieza igual, su nombre es el completo.
    std::string fullName(const std::string& comm, std::string_view executable) {
      const std::string_view base = executable.substr(executable.rfind('/') + 1);
      return comm.size() == 15 && base.starts_with(comm) ? std::string(base) : comm;
    }

    std::optional<Process> current(int pid) {
      return parseStat(read(fs::path("/proc") / std::to_string(pid) / "stat"));
    }

  } // namespace

  std::optional<Process> parseStat(std::string_view line) {
    const auto open = line.find('(');
    const auto close = line.rfind(')');
    if (open == std::string_view::npos || close == std::string_view::npos || close < open) {
      return std::nullopt;
    }
    // Desde el estado (campo 3 de proc(5)).
    const auto fields = words(line.substr(close + 1));
    if (fields.size() < 20) {
      return std::nullopt;
    }
    Process process;
    process.pid = number<int>(line.substr(0, open));
    process.name = std::string(line.substr(open + 1, close - open - 1));
    process.state = fields[0].front();
    process.parent = number<int>(fields[1]);
    process.kernel = (number<std::uint32_t>(fields[6]) & 0x00200000U) != 0; // PF_KTHREAD
    process.ticks = number<std::uint64_t>(fields[11]) + number<std::uint64_t>(fields[12]);
    process.threads = number<int>(fields[17]);
    process.start = number<std::uint64_t>(fields[19]);
    return process.pid > 0 ? std::optional(std::move(process)) : std::nullopt;
  }

  std::vector<Process> ProcessReader::read(const fs::path& proc) {
    const auto totals = system::cpu_stat::readTotals(proc / "stat");
    const std::uint64_t total = totals ? totals->total : 0;
    const std::uint64_t elapsed = m_total != 0 && total > m_total ? total - m_total : 0;
    m_total = total;
    const auto page = static_cast<std::uint64_t>(::sysconf(_SC_PAGESIZE));

    std::vector<Process> processes;
    std::unordered_map<int, Known> known;
    std::error_code ec;
    for (fs::directory_iterator it(proc, ec), end; !ec && it != end; it.increment(ec)) {
      const std::string id = it->path().filename().string();
      if (id.empty() || id.front() < '0' || id.front() > '9') {
        continue;
      }
      // Puede terminar entre una lectura y otra: lo que falte se queda vacío o se salta.
      auto process = parseStat(monitor::read(it->path() / "stat"));
      if (!process || process->kernel) {
        continue;
      }
      struct stat info{};
      if (::stat(it->path().c_str(), &info) != 0) {
        continue;
      }
      process->uid = info.st_uid;
      process->user = userName(info.st_uid);

      auto old = m_known.find(process->pid);
      const bool same = old != m_known.end() && old->second.start == process->start;
      Known entry = same ? std::move(old->second) : Known{.start = process->start, .ticks = process->ticks};
      // exec cambia el nombre sin cambiar de proceso.
      if (!same || entry.comm != process->name) {
        entry.comm = process->name;
        entry.command = monitor::read(it->path() / "cmdline");
        entry.name = fullName(process->name, std::string_view(entry.command.c_str()));
        while (!entry.command.empty() && entry.command.back() == '\0') {
          entry.command.pop_back();
        }
        std::ranges::replace(entry.command, '\0', ' ');
      }
      if (elapsed > 0 && process->ticks > entry.ticks) {
        process->cpu =
            std::min(100.0, 100.0 * static_cast<double>(process->ticks - entry.ticks) / static_cast<double>(elapsed));
      }
      entry.ticks = process->ticks;
      process->name = entry.name;
      process->command = entry.command;

      const std::string statm = monitor::read(it->path() / "statm");
      if (const auto sizes = words(statm); sizes.size() >= 3) {
        const auto resident = number<std::uint64_t>(sizes[1]);
        const auto shared = number<std::uint64_t>(sizes[2]);
        process->memory = (resident > shared ? resident - shared : 0) * page;
      }
      known.emplace(process->pid, std::move(entry));
      processes.push_back(std::move(*process));
    }
    m_known = std::move(known);
    return processes;
  }

  const std::string& ProcessReader::userName(uid_t uid) {
    const auto [it, added] = m_users.try_emplace(uid);
    if (added) {
      const passwd* entry = ::getpwuid(uid);
      it->second = entry != nullptr ? entry->pw_name : std::to_string(uid);
    }
    return it->second;
  }

  void sortProcesses(std::vector<Process>& processes, Column column, bool descending) {
    const auto compare = [column](const Process& a, const Process& b) -> std::partial_ordering {
      switch (column) {
      case Column::Name:
        return StringUtils::toLower(a.name) <=> StringUtils::toLower(b.name);
      case Column::User:
        return a.user <=> b.user;
      case Column::Cpu:
        // Con la precisión que se muestra: si no, los que marcan 0.0% cambian de sitio en cada lectura.
        return std::round(a.cpu * 10.0) <=> std::round(b.cpu * 10.0);
      case Column::Memory:
        return a.memory <=> b.memory;
      case Column::Pid:
        break;
      }
      return a.pid <=> b.pid;
    };
    std::ranges::sort(processes, [&](const Process& a, const Process& b) {
      const auto order = compare(a, b);
      if (order == 0) {
        return a.pid < b.pid; // los empates no bailan entre lecturas
      }
      return descending ? order > 0 : order < 0;
    });
  }

  bool matches(const Process& process, std::string_view query) {
    const auto wanted = StringUtils::toLower(std::string(query));
    const auto text = StringUtils::toLower(
        process.name + '\n' + process.command + '\n' + process.user + '\n' + std::to_string(process.pid)
    );
    return std::ranges::all_of(words(wanted), [&](std::string_view word) { return text.contains(word); });
  }

  bool critical(const Process& process) {
    static constexpr std::array<std::string_view, 16> kNames{
        "Hyprland",
        "niri",
        "sway",
        "mango",
        "umbriel",
        "labwc",
        "river",
        "okaru",
        "systemd",
        "systemd-logind",
        "dbus-broker",
        "dbus-daemon",
        "dbus-broker-launch",
        "Xwayland",
        "sddm",
        "greetd",
    };
    return process.pid == 1 || std::ranges::contains(kNames, std::string_view(process.name));
  }

  std::optional<std::chrono::seconds> runningTime(const Process& process) {
    const auto uptime = systemUptime();
    if (!uptime) {
      return std::nullopt;
    }
    const std::chrono::seconds started{process.start / static_cast<std::uint64_t>(::sysconf(_SC_CLK_TCK))};
    return std::max(std::chrono::seconds{0}, *uptime - started);
  }

  bool alive(const Process& process) {
    const auto now = current(process.pid);
    return now && now->start == process.start && now->state != 'Z';
  }

  SignalResult sendSignal(const Process& process, int signal) {
    // Con el pidfd abierto el pid ya no puede pasar a otro proceso entre comprobarlo y enviar la señal.
    const int fd = static_cast<int>(::syscall(SYS_pidfd_open, process.pid, 0));
    if (fd < 0) {
      return errno == ESRCH ? SignalResult::Gone : SignalResult::Failed;
    }
    SignalResult result = SignalResult::Gone;
    if (alive(process)) {
      if (::syscall(SYS_pidfd_send_signal, fd, signal, nullptr, 0) == 0) {
        result = SignalResult::Sent;
      } else {
        result = errno == ESRCH ? SignalResult::Gone
            : errno == EPERM    ? SignalResult::NotPermitted
                                : SignalResult::Failed;
      }
    }
    ::close(fd);
    return result;
  }

} // namespace okaru::monitor

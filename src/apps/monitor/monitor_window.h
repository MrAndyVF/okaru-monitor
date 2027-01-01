#pragma once

// OKARU: interfaz de okaru-monitor. Dos vistas: el resumen (CPU, memoria, GPU, red, núcleos y discos, como el panel
// Sistema del centro de control) y la lista de procesos, desde la que se terminan o matan.

#include "apps/monitor/processes.h"
#include "core/timer_manager.h"
#include "system/icon_resolver.h"
#include "system/system_monitor_service.h"
#include "ui/controls/scroll_view.h"
#include "ui/controls/virtual_list_view.h"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

class Button;
class Flex;
class Graph;
class Input;
class Label;
class Node;
class ProgressBar;
struct KeyboardEvent;

namespace okaru::apps {
  class OkaruApp;
}

namespace okaru::monitor {

  class MonitorWindow {
  public:
    MonitorWindow(apps::OkaruApp& app, bool visible);
    ~MonitorWindow();

  private:
    enum class View : std::uint8_t { Overview, Processes };
    enum class Scope : std::uint8_t { Mine, Apps, All };
    class Rows;

    struct Gauge {
      Graph* graph = nullptr;
      Label* value = nullptr;
      Label* detail = nullptr;
    };
    struct DiskRow {
      std::string path;
      Label* value = nullptr;
      ProgressBar* bar = nullptr;
    };
    struct Target {
      Process process;
      int signal = 0;
    };
    // Señal enviada: se vigila si el proceso se cierra o sigue ahí.
    struct Pending {
      Process process;
      std::chrono::steady_clock::time_point sentAt;
    };

    [[nodiscard]] std::unique_ptr<Node> build(float width, float height, float scale);
    [[nodiscard]] std::unique_ptr<Node> buildHeader(float scale);
    [[nodiscard]] std::unique_ptr<Node> buildOverview(float scale);
    [[nodiscard]] std::unique_ptr<Flex> buildGauge(Gauge& gauge, const std::string& title, float scale);
    [[nodiscard]] std::unique_ptr<Node> buildProcesses(float width, float scale);
    [[nodiscard]] std::unique_ptr<Node> buildColumns(float scale);
    [[nodiscard]] std::unique_ptr<Node> buildActions(float scale);
    [[nodiscard]] std::unique_ptr<Node> buildMenu(float width, float height, float scale);
    [[nodiscard]] std::unique_ptr<Node> buildConfirm(float width, float height, float scale);

    [[nodiscard]] bool onKey(const KeyboardEvent& event);
    void startMonitor();
    // Residente: cerrar la oculta y el proceso sigue, para que la próxima vez abra al instante.
    void open();
    void close();
    void forgetScene();
    void show(View view);
    void tick();
    void updateOverview();
    // Desliza los gráficos en cada cuadro mientras se vea el resumen.
    void animateGraphs();
    void scrollGraphs();
    void plotNetwork();
    void plotCores();
    void readProcesses();
    // Filtra y ordena lo ya leído.
    void refreshRows();
    void updateActions();
    void watchPending();
    void select(std::size_t index);
    [[nodiscard]] const Process* selected() const;
    void ask(int signal);
    void sendConfirmed();
    void setMessage(std::string text, bool error = false);
    [[nodiscard]] const std::string& iconFor(const Process& process);

    apps::OkaruApp& m_app;
    std::optional<SystemMonitorService> m_monitor; // vacío: oculta en un portátil
    ProcessReader m_reader;
    Timer m_timer;
    int m_ticks = 0;

    View m_view = View::Overview;
    Scope m_scope = Scope::Mine;
    Column m_column = Column::Cpu;
    bool m_descending = true;
    bool m_showUser = true;
    std::string m_query;
    std::vector<Process> m_processes;
    std::vector<Process> m_rows; // lo que muestra la lista
    int m_selectedPid = 0;
    std::uint64_t m_selectedStart = 0;
    std::optional<Target> m_confirm;
    std::optional<Pending> m_pending;
    std::optional<std::pair<float, float>> m_menuAt;
    std::string m_message;
    bool m_messageIsError = false;
    bool m_focusSearch = false;
    std::shared_ptr<int> m_alive = std::make_shared<int>(0);

    std::unique_ptr<Rows> m_adapter;
    ScrollViewState m_listScroll;
    ScrollViewState m_overviewScroll;
    IconResolver m_icons;
    std::unordered_map<std::string, std::string> m_iconByProgram; // ejecutable de cada .desktop → icono
    std::unordered_map<std::string, std::string> m_iconPaths;     // nombre y programa → ruta (vacía si no tiene)

    Gauge m_cpu;
    Gauge m_memory;
    Gauge m_gpu;
    Gauge m_network;
    std::vector<SystemStats> m_history; // lo que dibujan los gráficos
    std::chrono::steady_clock::time_point m_scrolledAt;
    // Pico de la red: la escala pasa de uno a otro poco a poco, no de golpe.
    double m_peakFrom = 0.0;
    double m_peak = 0.0;
    float m_progress = 1.0F;    // de la última muestra a la siguiente
    std::vector<Gauge> m_cores; // sin detalle
    Flex* m_coresGrid = nullptr;
    Label* m_coresLabel = nullptr;
    std::vector<DiskRow> m_disks;
    Label* m_uptime = nullptr;

    VirtualListView* m_list = nullptr;
    Input* m_search = nullptr;
    Label* m_count = nullptr;
    Label* m_empty = nullptr;
    Label* m_selectedName = nullptr;
    Label* m_selectedInfo = nullptr;
    Button* m_terminate = nullptr;
    Button* m_kill = nullptr;
  };

} // namespace okaru::monitor

#include "apps/monitor/monitor_window.h"

#include "apps/common/okaru_app.h"
#include "core/deferred_call.h"
#include "core/input/key_modifiers.h"
#include "core/input/key_symbols.h"
#include "core/process/process.h"
#include "i18n/i18n.h"
#include "render/animation/animation_manager.h"
#include "system/desktop_entry.h"
#include "system/disk_mounts.h"
#include "system/distro_info.h"
#include "system/format_units.h"
#include "system/hardware_info.h"
#include "ui/builders.h"
#include "ui/controls/context_menu.h"
#include "ui/controls/graph.h"
#include "ui/palette.h"
#include "ui/style.h"
#include "util/string_utils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <csignal>
#include <filesystem>
#include <format>
#include <fstream>
#include <linux/input-event-codes.h>
#include <sstream>
#include <unistd.h>
#include <utility>

namespace okaru::monitor {

  namespace {

    using i18n::tr;
    using i18n::trp;

    constexpr float kRowHeight = 34.0F;
    constexpr float kIconSize = 18.0F;
    constexpr float kUserWidth = 110.0F;
    constexpr float kCpuWidth = 76.0F;
    constexpr float kMemoryWidth = 96.0F;
    constexpr float kPidWidth = 84.0F;
    constexpr float kUserFrom = 760.0F; // más estrecha, la ventana deja sitio al nombre
    constexpr std::chrono::seconds kPatience{5};
    // Una muestra se publica algo después de tomarse (leer la GPU tarda): sin este margen la curva daría un tirón.
    constexpr std::chrono::milliseconds kSampleDelay{50};
    constexpr std::chrono::milliseconds kGraphFrame{20}; // avanza menos de un píxel por cuadro: más es gastar GPU

    constexpr int kCoreSamples = 40; // 20 s: un minuto no se distingue en un gráfico tan pequeño

    void plot(
        Graph* graph, std::size_t series, const std::vector<SystemStats>& history,
        const std::function<double(const SystemStats&)>& value
    ) {
      std::vector<float> values;
      values.reserve(history.size());
      for (const SystemStats& sample : history) {
        values.push_back(static_cast<float>(std::clamp(value(sample), 0.0, 1.0)));
      }
      graph->setSeries(series, std::move(values));
      graph->markLayoutDirty();
    }

    std::string percent(double value) { return std::format("{:.0F}%", value); }

    std::string bytes(std::uint64_t value) {
      constexpr double kMib = 1024.0 * 1024.0;
      const double mib = static_cast<double>(value) / kMib;
      return mib >= 1024.0 ? std::format("{:.1F} GiB", mib / 1024.0)
          : mib >= 10.0    ? std::format("{:.0F} MiB", mib)
                           : std::format("{:.1F} MiB", mib);
    }

    std::string duration(std::chrono::seconds total) {
      const auto minutes = total.count() / 60;
      if (minutes < 1) {
        return tr("apps.monitor.time.seconds", "s", total.count());
      }
      if (minutes < 60) {
        return tr("apps.monitor.time.minutes", "m", minutes);
      }
      if (minutes < 60 * 24) {
        return tr("apps.monitor.time.hours", "h", minutes / 60, "m", minutes % 60);
      }
      return tr("apps.monitor.time.days", "d", minutes / (60 * 24), "h", minutes / 60 % 24);
    }

    std::unique_ptr<Label> text(std::string value, float scale, ColorRole role = ColorRole::OnSurfaceVariant) {
      return ui::label({
          .text = std::move(value),
          .fontSize = Style::fontSizeCaption * scale,
          .color = colorSpecFromRole(role),
          .maxLines = 1,
      });
    }

    std::unique_ptr<Label> title(std::string value, float scale) {
      return ui::label({
          .text = std::move(value),
          .fontSize = Style::fontSizeTitle * scale,
          .fontWeight = FontWeight::Bold,
          .maxLines = 1,
          .flexGrow = 1.0F,
      });
    }

    std::unique_ptr<Flex> card(float scale) {
      return ui::column({
          .align = FlexAlign::Stretch,
          .configure = [scale](Flex& section) {
            section.setCardStyle(scale, 1.0F);
            section.setGap(Style::spaceSm * scale);
            section.setPadding(Style::spaceMd * scale);
          },
      });
    }

    // El fondo por defecto es el color de la tarjeta: una barra a 0 % no se vería.
    ColorSpec barTrack() { return colorSpecFromRole(ColorRole::OutlineVariant, 0.5F); }

    // Programa que lanza un Exec: sin `env VAR=…` ni ruta.
    std::string programOf(const std::string& exec) {
      std::istringstream stream(exec);
      std::string word;
      while (stream >> word) {
        std::erase(word, '"');
        if (word != "env" && !word.contains('=')) {
          return word.substr(word.rfind('/') + 1);
        }
      }
      return {};
    }

    // Con batería no se mide mientras está oculta: leer la GPU puede impedir que la dedicada se duerma.
    bool hasBattery() {
      std::error_code ec;
      for (const auto& supply : std::filesystem::directory_iterator("/sys/class/power_supply", ec)) {
        std::string type;
        std::string scope; // «Device»: la de un ratón o unos auriculares
        std::getline(std::ifstream(supply.path() / "type"), type);
        std::getline(std::ifstream(supply.path() / "scope"), scope);
        if (type == "Battery" && scope != "Device") {
          return true;
        }
      }
      return false;
    }

  } // namespace

  // Una fila por proceso; la lista solo crea las visibles.
  class MonitorWindow::Rows final : public VirtualListAdapter {
  public:
    explicit Rows(MonitorWindow& owner) : m_owner(owner) {}

    void setScale(float scale) { m_scale = scale; }
    void touch() { ++m_revision; }

    [[nodiscard]] std::size_t itemCount() const override { return m_owner.m_rows.size(); }
    [[nodiscard]] std::uint64_t itemKey(std::size_t index) const override {
      return static_cast<std::uint64_t>(m_owner.m_rows[index].pid);
    }
    [[nodiscard]] std::uint64_t itemRevision(std::size_t /*index*/) const override { return m_revision; }
    [[nodiscard]] bool itemInteractive(std::size_t /*index*/) const override { return true; }
    [[nodiscard]] float measureItem(Renderer& /*renderer*/, std::size_t /*index*/, float /*width*/) override {
      return kRowHeight * m_scale;
    }
    [[nodiscard]] std::unique_ptr<Node> createItem() override {
      return std::make_unique<Row>(m_scale, m_owner.m_showUser);
    }
    void bindItem(Renderer& renderer, Node& item, std::size_t index, float width, bool hovered) override {
      if (index >= m_owner.m_rows.size()) {
        return;
      }
      const Process& process = m_owner.m_rows[index];
      const Process* chosen = m_owner.selected();
      // Sin barra de desplazamiento las filas son más anchas: su hueco se deja igual para no salirse de los títulos.
      const float reserved = (Style::scrollbarWidth + Style::scrollbarGap) * m_scale;
      const float free = m_owner.m_list != nullptr ? m_owner.m_list->width() - width : reserved;
      static_cast<Row&>(item).setPadding(
          0.0F, Style::spaceMd * m_scale + std::max(0.0F, reserved - free), 0.0F, Style::spaceMd * m_scale
      );
      static_cast<Row&>(item).bind(
          renderer, process, m_owner.iconFor(process), width, chosen != nullptr && chosen->pid == process.pid, hovered
      );
    }
    void onActivate(std::size_t index) override { m_owner.select(index); }
    void onSecondaryActivate(std::size_t index, float x, float y, std::uint32_t /*serial*/) override {
      m_owner.select(index);
      m_owner.m_menuAt = {x, y};
      DeferredCall::callLater([&owner = m_owner] { owner.m_app.requestRebuild(); });
    }

  private:
    class Row final : public Flex {
    public:
      Row(float scale, bool showUser) : m_scale(scale) {
        setDirection(FlexDirection::Horizontal);
        setAlign(FlexAlign::Center);
        setGap(Style::spaceSm * scale);
        setPadding(0.0F, Style::spaceMd * scale);
        const float size = kIconSize * scale;
        m_icon = static_cast<Image*>(addChild(ui::image({.fit = ImageFit::Contain, .width = size, .height = size})));
        m_glyph = static_cast<Glyph*>(addChild(
            ui::glyph({.glyph = "settings", .glyphSize = size, .color = colorSpecFromRole(ColorRole::OnSurfaceVariant)})
        ));
        auto name = text("", scale, ColorRole::OnSurface);
        name->setFlexGrow(1.0F);
        m_name = static_cast<Label*>(addChild(std::move(name)));
        if (showUser) {
          m_user = add(kUserWidth, TextAlign::Start);
        }
        m_cpu = add(kCpuWidth, TextAlign::End);
        m_memory = add(kMemoryWidth, TextAlign::End);
        m_pid = add(kPidWidth, TextAlign::End);
      }

      void bind(
          Renderer& renderer, const Process& process, const std::string& icon, float width, bool chosen, bool hovered
      ) {
        setMinWidth(width);
        setMaxWidth(width);
        setMinHeight(kRowHeight * m_scale);
        const int target = static_cast<int>(kIconSize * m_scale * 2.0F);
        if (icon != m_iconPath) {
          m_iconPath = icon;
          if (icon.empty()) {
            m_icon->clear(renderer);
          } else {
            (void)m_icon->setSourceFile(renderer, icon, target, true);
          }
        }
        m_icon->setVisible(!icon.empty());
        m_icon->setParticipatesInLayout(!icon.empty());
        m_glyph->setVisible(icon.empty());
        m_glyph->setParticipatesInLayout(icon.empty());

        setFill(
            chosen        ? colorSpecFromRole(ColorRole::PrimaryContainer)
                : hovered ? colorSpecFromRole(ColorRole::OnSurface, 0.06F)
                          : clearColorSpec()
        );
        const ColorRole strong = chosen ? ColorRole::OnPrimaryContainer : ColorRole::OnSurface;
        const ColorRole quiet = chosen ? ColorRole::OnPrimaryContainer : ColorRole::OnSurfaceVariant;
        m_glyph->setColor(colorSpecFromRole(quiet));
        set(m_name, process.name, strong);
        if (m_user != nullptr) {
          set(m_user, process.user, quiet);
        }
        // Lo que no gasta se queda en segundo plano.
        set(m_cpu, std::format("{:.1F}%", process.cpu), process.cpu >= 0.05 ? strong : quiet);
        set(m_memory, bytes(process.memory), strong);
        set(m_pid, std::to_string(process.pid), quiet);
      }

    private:
      Label* add(float width, TextAlign align) {
        auto cell = text("", m_scale);
        cell->setMinWidth(width * m_scale);
        cell->setMaxWidth(width * m_scale);
        cell->setTextAlign(align);
        return static_cast<Label*>(addChild(std::move(cell)));
      }
      static void set(Label* cell, const std::string& value, ColorRole role) {
        cell->setText(value);
        cell->setColor(colorSpecFromRole(role));
      }

      float m_scale;
      std::string m_iconPath;
      Image* m_icon = nullptr;
      Glyph* m_glyph = nullptr;
      Label* m_name = nullptr;
      Label* m_user = nullptr;
      Label* m_cpu = nullptr;
      Label* m_memory = nullptr;
      Label* m_pid = nullptr;
    };

    MonitorWindow& m_owner;
    float m_scale = 1.0F;
    std::uint64_t m_revision = 1;
  };

  MonitorWindow::MonitorWindow(apps::OkaruApp& app, bool visible)
      : m_app(app), m_adapter(std::make_unique<Rows>(*this)) {
    m_app.setBuild([this](float width, float height, float scale) { return build(width, height, scale); });
    m_app.setKeyHandler([this](const KeyboardEvent& event) { return onKey(event); });
    m_app.setAfterBuild([this] {
      if (std::exchange(m_focusSearch, false) && m_search != nullptr) {
        m_app.focus(m_search->inputArea());
      }
      animateGraphs();
    });
    m_app.setCloseRequestCallback([this] {
      close();
      return false;
    });
    // Otra instancia: se abre o, si ya estaba abierta, reaparece delante en el escritorio actual.
    m_app.setToggleCallback([this] {
      if (!m_app.hidden()) {
        close();
      }
      DeferredCall::callLater([this] { open(); });
    });
    if (visible || !hasBattery()) {
      startMonitor();
    }
    if (visible) {
      m_timer.startRepeating(std::chrono::seconds(1), [this] { tick(); });
    }
  }

  MonitorWindow::~MonitorWindow() = default;

  void MonitorWindow::startMonitor() {
    auto config = m_app.config().config().system.monitor; // conserva el sensor de temperatura elegido
    config.enabled = true;
    // Todas a la vez: el historial sigue a la más rápida y una más lenta saldría en escalones.
    config.cpuPollSeconds = config.gpuPollSeconds = 0.5F;
    config.memoryPollSeconds = config.networkPollSeconds = 0.5F;
    m_monitor.emplace(config);
    m_monitor->retainCpuTemp();
    m_monitor->retainCpuCores();
    m_monitor->retainGpuTemp();
    m_monitor->retainGpuUsage();
    m_monitor->retainGpuVram();
  }

  void MonitorWindow::open() {
    if (!m_monitor) {
      startMonitor();
    }
    m_timer.startRepeating(std::chrono::seconds(1), [this] { tick(); });
    m_app.show();
  }

  void MonitorWindow::close() {
    m_timer.stop();
    m_app.hide();
    // Después de que hide() destruya la escena. La próxima vez empieza como recién abierta.
    DeferredCall::callLater([this] {
      forgetScene();
      m_view = View::Overview;
      m_query.clear();
      m_selectedPid = 0;
      m_confirm.reset();
      m_pending.reset();
      m_menuAt.reset();
      m_message.clear();
      m_processes.clear();
      m_rows.clear();
      m_overviewScroll = {};
      m_listScroll = {};
      m_iconByProgram.clear(); // se pueden instalar apps mientras está oculta
      m_iconPaths.clear();
      if (hasBattery()) {
        m_monitor.reset();
      }
    });
  }

  void MonitorWindow::tick() {
    ++m_ticks;
    if (m_view == View::Processes && m_ticks % 2 == 0) {
      readProcesses();
    }
    watchPending();
    m_app.invalidate();
  }

  void MonitorWindow::show(View view) {
    if (m_view == view) {
      return;
    }
    m_view = view;
    m_menuAt.reset();
    if (view == View::Processes) {
      readProcesses();
    }
    m_app.requestRebuild();
  }

  // ── Escena ─────────────────────────────────────────────────────────────────────────────────────────

  void MonitorWindow::forgetScene() {
    m_cpu = m_memory = m_gpu = m_network = {};
    m_cores.clear();
    m_coresGrid = nullptr;
    m_coresLabel = nullptr;
    m_disks.clear();
    m_uptime = nullptr;
    m_list = nullptr;
    m_search = nullptr;
    m_count = nullptr;
    m_empty = nullptr;
    m_selectedName = nullptr;
    m_selectedInfo = nullptr;
    m_terminate = nullptr;
    m_kill = nullptr;
  }

  std::unique_ptr<Node> MonitorWindow::build(float width, float height, float scale) {
    forgetScene();

    auto root = ui::node({.width = width, .height = height});
    root->addChild(ui::box({.fill = colorSpecFromRole(ColorRole::Surface), .width = width, .height = height}));
    auto main = ui::column({.align = FlexAlign::Stretch, .gap = 0.0F, .width = width, .height = height});
    m_app.setDragNode(main->addChild(buildHeader(scale)));
    main->addChild(m_view == View::Overview ? buildOverview(scale) : buildProcesses(width, scale));
    root->addChild(std::move(main));
    if (m_menuAt && selected() != nullptr) {
      root->addChild(buildMenu(width, height, scale));
    }
    if (m_confirm) {
      root->addChild(buildConfirm(width, height, scale));
    }
    if (m_view == View::Overview) {
      updateOverview();
    } else {
      refreshRows();
    }
    return root;
  }

  std::unique_ptr<Node> MonitorWindow::buildHeader(float scale) {
    auto header = ui::row({
        .align = FlexAlign::Center,
        .gap = Style::spaceSm * scale,
        .paddingH = Style::spaceMd * scale,
        .height = 52.0F * scale,
    });
    header->addChild(
        ui::glyph({
            .glyph = "activity",
            .glyphSize = Style::fontSizeTitle * scale,
            .color = colorSpecFromRole(ColorRole::Primary),
        })
    );
    header->addChild(title(tr("apps.monitor.title"), scale));
    header->addChild(
        ui::segmented({
            .options =
                std::vector<ui::SegmentedOption>{
                    {.label = tr("apps.monitor.overview"), .glyph = "chart-line", .tooltip = "Ctrl+1"},
                    {.label = tr("apps.monitor.processes"), .glyph = "list", .tooltip = "Ctrl+2"},
                },
            .selectedIndex = static_cast<std::size_t>(m_view),
            .scale = scale,
            .compact = true,
            .onChange = [this](std::size_t index) {
              DeferredCall::callLater([this, index] { show(static_cast<View>(index)); });
            },
        })
    );
    header->addChild(
        ui::button({
            .glyph = "x",
            .variant = ButtonVariant::Ghost,
            .tooltip = tr("apps.monitor.close"),
            .onClick = [this] { close(); },
        })
    );
    return header;
  }

  // ── Resumen ────────────────────────────────────────────────────────────────────────────────────────

  std::unique_ptr<Flex> MonitorWindow::buildGauge(Gauge& gauge, const std::string& name, float scale) {
    auto section = card(scale);
    section->addChild(
        ui::row(
            {.align = FlexAlign::Center, .gap = Style::spaceSm * scale}, title(name, scale),
            ui::label({
                .out = &gauge.value,
                .text = "--",
                .fontSize = Style::fontSizeTitle * scale,
                .fontWeight = FontWeight::Bold,
                .color = colorSpecFromRole(ColorRole::Primary),
            })
        )
    );
    auto graph = std::make_unique<Graph>();
    graph->setFillOpacity(0.15F);
    graph->setLineWidth(1.5F * scale);
    graph->setSize(0.0F, 84.0F * scale); // mínimo: crece con la ventana
    graph->setFlexGrow(1.0F);
    graph->setColor(colorSpecFromRole(ColorRole::Primary));
    graph->setColor2(colorSpecFromRole(ColorRole::Secondary));
    gauge.graph = static_cast<Graph*>(section->addChild(std::move(graph)));
    auto detail = text(" ", scale);
    gauge.detail = static_cast<Label*>(section->addChild(std::move(detail)));
    return section;
  }

  std::unique_ptr<Node> MonitorWindow::buildOverview(float scale) {
    std::vector<std::unique_ptr<Flex>> cards;
    cards.push_back(buildGauge(m_cpu, tr("apps.monitor.cpu"), scale));

    auto cores = card(scale);
    cores->addChild(
        ui::row(
            {.align = FlexAlign::Center, .gap = Style::spaceSm * scale}, title(tr("apps.monitor.cores"), scale),
            ui::label({
                .out = &m_coresLabel,
                .fontSize = Style::fontSizeCaption * scale,
                .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            })
        )
    );
    cores->addChild(
        ui::column({.out = &m_coresGrid, .align = FlexAlign::Stretch, .gap = Style::spaceXs * scale, .flexGrow = 1.0F})
    );
    m_coresGrid->setMinHeight(84.0F * scale);
    cards.push_back(std::move(cores));
    cards.push_back(buildGauge(m_memory, tr("apps.monitor.memory"), scale));
    if (m_monitor->hasGpu()) {
      cards.push_back(buildGauge(m_gpu, tr("apps.monitor.gpu"), scale));
    }
    cards.push_back(buildGauge(m_network, tr("apps.monitor.network"), scale));

    auto disks = card(scale);
    disks->addChild(title(tr("apps.monitor.disks"), scale));
    for (const DiskMount& mount : physicalDiskMounts()) {
      DiskRow& disk = m_disks.emplace_back(mount.path);
      auto name = text(mount.path, scale, ColorRole::OnSurface);
      name->setFlexGrow(1.0F);
      disks->addChild(
          ui::row(
              {.align = FlexAlign::Center, .gap = Style::spaceSm * scale}, std::move(name),
              ui::label({
                  .out = &disk.value,
                  .fontSize = Style::fontSizeCaption * scale,
                  .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
              })
          )
      );
      disks->addChild(ui::progressBar({.out = &disk.bar, .track = barTrack(), .height = 3.0F * scale}));
    }

    auto info = card(scale);
    info->addChild(title(tr("apps.monitor.system"), scale));
    const auto line = [&](const char* key, std::string value) {
      auto label = text(std::move(value), scale, ColorRole::OnSurface);
      label->setFlexGrow(1.0F);
      label->setTextAlign(TextAlign::End);
      Label* out = label.get();
      info->addChild(
          ui::row({.align = FlexAlign::Center, .gap = Style::spaceMd * scale}, text(tr(key), scale), std::move(label))
      );
      return out;
    };
    line("apps.monitor.info.processor", cpuModelName());
    line("apps.monitor.info.graphics", gpuLabel());
    line("apps.monitor.info.distro", distroLabel());
    line("apps.monitor.info.kernel", kernelLabel());
    m_uptime = line("apps.monitor.info.uptime", "");
    const float gap = Style::spaceMd * scale;
    auto scroll = ui::scrollView({
        .state = &m_overviewScroll,
        .contentScale = scale,
        .viewportPaddingH = gap,
        .viewportPaddingV = 0.0F,
        .flexGrow = 1.0F,
        .configure = [](ScrollView& view) { view.setFillViewport(true); },
    });
    Flex* content = scroll->content();
    content->setGap(gap);
    content->setAlign(FlexAlign::Stretch);
    // Los gráficos, de dos en dos, se reparten el alto; si sobra uno, ocupa la fila entera.
    for (std::size_t i = 0; i < cards.size(); i += 2) {
      auto row = ui::row({.align = FlexAlign::Stretch, .gap = gap, .flexGrow = 1.0F});
      for (std::size_t j = i; j < std::min(i + 2, cards.size()); ++j) {
        cards[j]->setFlexGrow(1.0F);
        row->addChild(std::move(cards[j]));
      }
      content->addChild(std::move(row));
    }
    disks->setFlexGrow(1.0F);
    info->setFlexGrow(1.0F);
    content->addChild(ui::row({.align = FlexAlign::Stretch, .gap = gap}, std::move(disks), std::move(info)));
    content->addChild(ui::node({.height = 1.0F}));
    return scroll;
  }

  void MonitorWindow::animateGraphs() {
    AnimationManager* animations = m_cpu.graph != nullptr ? m_cpu.graph->animationManager() : nullptr;
    if (animations == nullptr) {
      return;
    }
    animations->cancelForOwner(this);
    // Solo da un aviso por cuadro (la posición sale del reloj) y se repite al terminar.
    animations->animateTimer(
        0.0F, 1.0F, 1000.0F, Easing::Linear, [this](float) { scrollGraphs(); }, [this] { animateGraphs(); }, this
    );
  }

  void MonitorWindow::scrollGraphs() {
    const auto now = std::chrono::steady_clock::now();
    if (m_cpu.graph == nullptr || now - m_scrolledAt < kGraphFrame) {
      return;
    }
    m_scrolledAt = now;
    const auto sampledAt = m_monitor->history(1).back().sampledAt;
    if (sampledAt != m_history.back().sampledAt && now >= sampledAt + kSampleDelay) {
      updateOverview();
    }
    const std::chrono::duration<float> elapsed = now - m_history.back().sampledAt - kSampleDelay;
    const std::chrono::duration<float> interval = m_monitor->historySampleInterval();
    m_progress = std::clamp(elapsed / interval, 0.0F, 1.0F);
    if (m_peakFrom != m_peak) {
      plotNetwork();
      if (m_progress >= 1.0F) {
        m_peakFrom = m_peak;
      }
    }
    for (const Gauge* gauge : {&m_cpu, &m_memory, &m_gpu, &m_network}) {
      if (gauge->graph != nullptr) {
        gauge->graph->setScroll(m_progress - 1.0F); // una muestra por detrás: la curva une puntos reales
      }
    }
    for (const Gauge& core : m_cores) {
      core.graph->setScroll(m_progress - 1.0F);
    }
    m_app.invalidate();
  }

  void MonitorWindow::plotCores() {
    const std::size_t count = m_history.back().cpuCoreUsagePercent.size();
    if (count > m_cores.size()) { // los núcleos llegan con la segunda muestra
      const float gap = m_coresGrid->gap();
      while (!m_coresGrid->children().empty()) {
        m_coresGrid->removeChild(m_coresGrid->children().back().get());
      }
      m_cores.clear();
      const std::size_t rows = std::clamp<std::size_t>((count + 7) / 8, 1, 4);
      const std::size_t columns = (count + rows - 1) / rows;
      for (std::size_t i = 0; i < rows * columns; ++i) {
        if (i % columns == 0) {
          m_coresGrid->addChild(ui::row({.align = FlexAlign::Stretch, .gap = gap, .flexGrow = 1.0F}));
        }
        auto cell = ui::column({.align = FlexAlign::Stretch, .flexGrow = 1.0F});
        if (i < count) { // los huecos de la última fila quedan vacíos
          cell->setFill(barTrack());
          cell->setRadius(gap);
          auto& core = m_cores.emplace_back();
          auto value = ui::row(
              {.paddingH = gap},
              ui::label({
                  .out = &core.value,
                  .fontSize = Style::fontSizeMini * gap / Style::spaceXs,
                  .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
              })
          );
          value->setVisible(columns <= 8); // con más no cabe
          cell->addChild(std::move(value));
          auto graph = std::make_unique<Graph>();
          graph->setFillOpacity(0.3F);
          graph->setLineWidth(gap / Style::spaceXs);
          graph->setFlexGrow(1.0F);
          core.graph = static_cast<Graph*>(cell->addChild(std::move(graph)));
        }
        m_coresGrid->children().back()->addChild(std::move(cell));
      }
    }
    const std::vector<SystemStats> recent(m_history.end() - kCoreSamples, m_history.end());
    for (std::size_t i = 0; i < m_cores.size(); ++i) {
      const auto usage = [i](const SystemStats& s) { // uno apagado desaparece de /proc/stat
        return i < s.cpuCoreUsagePercent.size() ? s.cpuCoreUsagePercent[i] : 0.0;
      };
      plot(m_cores[i].graph, 0, recent, [&usage](const SystemStats& s) { return usage(s) / 100.0; });
      m_cores[i].value->setText(percent(usage(recent.back())));
    }
  }

  void MonitorWindow::plotNetwork() {
    const double peak = std::lerp(m_peakFrom, m_peak, static_cast<double>(m_progress));
    plot(m_network.graph, 0, m_history, [peak](const SystemStats& s) { return s.netRxBytesPerSec / peak; });
    plot(m_network.graph, 1, m_history, [peak](const SystemStats& s) { return s.netTxBytesPerSec / peak; });
  }

  void MonitorWindow::updateOverview() {
    if (m_cpu.graph == nullptr) {
      return;
    }
    const SystemStats now = m_monitor->latest();
    m_history = m_monitor->history();
    const std::string separator = "  ·  ";

    plot(m_cpu.graph, 0, m_history, [](const SystemStats& s) { return s.cpuUsagePercent / 100.0; });
    m_cpu.value->setText(percent(now.cpuUsagePercent));
    std::string detail = tr("apps.monitor.load", "value", std::format("{:.2F}", now.loadAvg1));
    if (now.cpuFreqAvailable) {
      detail = std::format("{:.2F} GHz", now.cpuFreqMhz / 1000.0) + separator + detail;
    }
    if (now.cpuTempC) {
      detail = std::format("{:.0F} °C", *now.cpuTempC) + separator + detail;
    }
    m_cpu.detail->setText(detail);

    plot(m_memory.graph, 0, m_history, [](const SystemStats& s) { return s.ramUsagePercent / 100.0; });
    m_memory.value->setText(percent(now.ramUsagePercent));
    detail = FormatUnits::formatBinaryMibUsageAsGib(now.ramUsedMb, now.ramTotalMb);
    if (now.swapTotalMb > 0) {
      detail += separator
          + tr("apps.monitor.swap", "value", FormatUnits::formatBinaryMibUsageAsGib(now.swapUsedMb, now.swapTotalMb));
    }
    m_memory.detail->setText(detail);

    if (m_gpu.graph != nullptr) {
      plot(m_gpu.graph, 0, m_history, [](const SystemStats& s) { return s.gpuUsagePercent.value_or(0.0) / 100.0; });
      m_gpu.value->setText(now.gpuUsagePercent ? percent(*now.gpuUsagePercent) : "--");
      detail.clear();
      if (now.gpuTempC) {
        detail = std::format("{:.0F} °C", *now.gpuTempC);
      }
      if (now.gpuVramUsedBytes) {
        detail += detail.empty() ? "" : separator;
        detail +=
            tr("apps.monitor.vram", "value",
               now.gpuVramTotalBytes ? bytes(*now.gpuVramUsedBytes) + " / " + bytes(*now.gpuVramTotalBytes)
                                     : bytes(*now.gpuVramUsedBytes));
      }
      m_gpu.detail->setText(detail.empty() ? tr("apps.monitor.waiting") : detail);
    }

    // La red no tiene máximo: se dibuja contra el pico visible, con un suelo para que el ruido no parezca tráfico.
    const double shown = std::lerp(m_peakFrom, m_peak, static_cast<double>(m_progress));
    m_peak = 100'000.0;
    for (const SystemStats& sample : m_history) {
      m_peak = std::max({m_peak, sample.netRxBytesPerSec, sample.netTxBytesPerSec});
    }
    m_peakFrom = shown > 0.0 ? shown : m_peak;
    m_progress = 0.0F;
    plotNetwork();
    m_network.value->setText("↓ " + FormatUnits::formatDecimalBytesPerSecond(now.netRxBytesPerSec));
    m_network.detail->setText(
        "↑ "
        + FormatUnits::formatDecimalBytesPerSecond(now.netTxBytesPerSec)
        + separator
        + tr("apps.monitor.peak", "value", FormatUnits::formatDecimalBytesPerSecond(m_peak))
    );

    const auto& usage = now.cpuCoreUsagePercent;
    plotCores();
    if (!usage.empty()) {
      m_coresLabel->setText(
          trp("apps.monitor.cores-info", static_cast<long>(usage.size()), "value", percent(std::ranges::max(usage)))
      );
    }

    for (const DiskRow& disk : m_disks) {
      std::error_code ec;
      const auto space = std::filesystem::space(disk.path, ec);
      if (ec || space.capacity == 0) {
        continue;
      }
      const auto used = static_cast<double>(space.capacity - space.free);
      const double share = used / (used + static_cast<double>(space.available)); // como df: sin lo reservado a root
      disk.bar->setProgress(static_cast<float>(share));
      disk.bar->setFill(colorSpecFromRole(share >= 0.9 ? ColorRole::Error : ColorRole::Primary));
      disk.value->setText(
          FormatUnits::formatDecimalBytesUsage(used, static_cast<double>(space.capacity))
          + separator
          + percent(share * 100.0)
      );
    }
    if (const auto uptime = systemUptime()) {
      m_uptime->setText(duration(*uptime));
    }
  }

  // ── Procesos ───────────────────────────────────────────────────────────────────────────────────────

  std::unique_ptr<Node> MonitorWindow::buildProcesses(float width, float scale) {
    m_showUser = width >= kUserFrom * scale;
    auto page = ui::column({.align = FlexAlign::Stretch, .gap = 0.0F, .flexGrow = 1.0F});

    auto tools = ui::row({
        .align = FlexAlign::Center,
        .gap = Style::spaceSm * scale,
        .paddingV = Style::spaceXs * scale,
        .paddingH = Style::spaceMd * scale,
    });
    tools->addChild(
        ui::input({
            .out = &m_search,
            .value = m_query,
            .placeholder = tr("apps.monitor.search"),
            .fontSize = Style::fontSizeBody * scale,
            .controlHeight = Style::controlHeightSm * scale,
            .clearButtonEnabled = true,
            .flexGrow = 1.0F,
            .onChange = [this](const std::string& value) {
              m_query = value;
              refreshRows();
              m_app.invalidate();
            },
        })
    );
    tools->addChild(
        ui::segmented({
            .options =
                std::vector<ui::SegmentedOption>{
                    {.label = tr("apps.monitor.scope.mine"), .tooltip = tr("apps.monitor.scope.mine-hint")},
                    {.label = tr("apps.monitor.scope.apps"), .tooltip = tr("apps.monitor.scope.apps-hint")},
                    {.label = tr("apps.monitor.scope.all"), .tooltip = tr("apps.monitor.scope.all-hint")},
                },
            .selectedIndex = static_cast<std::size_t>(m_scope),
            .scale = scale,
            .compact = true,
            .onChange = [this](std::size_t index) {
              m_scope = static_cast<Scope>(index);
              refreshRows();
              m_app.invalidate();
            },
        })
    );
    page->addChild(std::move(tools));
    page->addChild(buildColumns(scale));
    page->addChild(ui::separator({.color = colorSpecFromRole(ColorRole::OutlineVariant)}));
    page->addChild(
        ui::label({
            .out = &m_empty,
            .text = tr("apps.monitor.empty"),
            .fontSize = Style::fontSizeBody * scale,
            .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
            .textAlign = TextAlign::Center,
            .visible = false,
            .participatesInLayout = false,
        })
    );
    m_adapter->setScale(scale);
    m_adapter->touch();
    page->addChild(
        ui::virtualListView({
            .out = &m_list,
            .state = &m_listScroll,
            .contentScale = scale,
            .adapter = m_adapter.get(),
            .flexGrow = 1.0F,
        })
    );
    page->addChild(buildActions(scale));
    return page;
  }

  std::unique_ptr<Node> MonitorWindow::buildColumns(float scale) {
    // Mismos márgenes que las filas; a la derecha, el sitio de la barra de desplazamiento.
    auto header = ui::row({
        .align = FlexAlign::Center,
        .gap = Style::spaceSm * scale,
        .configure = [scale](Flex& row) {
          row.setPadding(
              0.0F, (Style::spaceMd + Style::scrollbarWidth + Style::scrollbarGap) * scale, 0.0F, Style::spaceMd * scale
          );
        },
    });
    const auto column = [&](Column id, const char* key, float width) {
      const bool active = m_column == id;
      const std::string label = tr(key);
      auto button = ui::button({
          .text = active ? label + (m_descending ? " ↓" : " ↑") : label,
          .fontSize = Style::fontSizeCaption * scale,
          .controlHeight = Style::controlHeightSm * scale,
          .contentAlign = width > 0.0F && id != Column::User ? ButtonContentAlign::End : ButtonContentAlign::Start,
          .variant = ButtonVariant::Ghost,
          .tooltip = tr("apps.monitor.sort-by", "column", label),
          .paddingH = 0.0F,
          .onClick = [this, id, active] {
            // La primera vez, lo útil arriba: lo que más gasta, o la A.
            m_descending = active ? !m_descending : id == Column::Cpu || id == Column::Memory;
            m_column = id;
            DeferredCall::callLater([this] { m_app.requestRebuild(); });
          },
      });
      if (width > 0.0F) {
        button->setMinWidth(width * scale);
        button->setMaxWidth(width * scale);
      } else {
        button->setFlexGrow(1.0F);
      }
      header->addChild(std::move(button));
    };
    column(Column::Name, "apps.monitor.column.name", 0.0F);
    if (m_showUser) {
      column(Column::User, "apps.monitor.column.user", kUserWidth);
    }
    column(Column::Cpu, "apps.monitor.column.cpu", kCpuWidth);
    column(Column::Memory, "apps.monitor.column.memory", kMemoryWidth);
    column(Column::Pid, "apps.monitor.column.pid", kPidWidth);
    return header;
  }

  std::unique_ptr<Node> MonitorWindow::buildActions(float scale) {
    auto bar = ui::row({
        .align = FlexAlign::Center,
        .gap = Style::spaceSm * scale,
        .paddingV = Style::spaceSm * scale,
        .paddingH = Style::spaceMd * scale,
        .fill = colorSpecFromRole(ColorRole::SurfaceContainerLow),
    });
    auto about = ui::column({.align = FlexAlign::Stretch, .gap = 2.0F * scale, .flexGrow = 1.0F});
    auto name = text(" ", scale, ColorRole::OnSurface);
    name->setFontWeight(FontWeight::SemiBold);
    m_selectedName = static_cast<Label*>(about->addChild(std::move(name)));
    m_selectedInfo = static_cast<Label*>(about->addChild(text(" ", scale)));
    bar->addChild(std::move(about));
    m_count = static_cast<Label*>(bar->addChild(text("", scale)));
    bar->addChild(
        ui::button({
            .out = &m_terminate,
            .text = tr("apps.monitor.terminate"),
            .variant = ButtonVariant::Outline,
            .tooltip = tr("apps.monitor.terminate-hint"),
            .onClick = [this] { ask(SIGTERM); },
        })
    );
    bar->addChild(
        ui::button({
            .out = &m_kill,
            .text = tr("apps.monitor.kill"),
            .variant = ButtonVariant::Destructive,
            .tooltip = tr("apps.monitor.kill-hint"),
            .onClick = [this] { ask(SIGKILL); },
        })
    );
    return bar;
  }

  void MonitorWindow::readProcesses() {
    if (m_iconByProgram.empty()) {
      refreshDesktopEntriesIfSourcesChanged();
      for (const DesktopEntry& entry : desktopEntries()) {
        if (const std::string program = programOf(entry.exec); !program.empty() && !entry.icon.empty()) {
          m_iconByProgram.try_emplace(StringUtils::toLower(program), entry.icon);
        }
      }
    }
    m_processes = m_reader.read();
    refreshRows();
  }

  void MonitorWindow::refreshRows() {
    m_rows.clear();
    const uid_t me = ::getuid();
    for (const Process& process : m_processes) {
      if ((m_scope != Scope::All && process.uid != me)
          || (m_scope == Scope::Apps && iconFor(process).empty())
          || !matches(process, m_query)) {
        continue;
      }
      m_rows.push_back(process);
    }
    sortProcesses(m_rows, m_column, m_descending);
    if (m_list == nullptr) {
      return;
    }
    m_adapter->touch();
    m_list->notifyDataChanged();
    m_empty->setVisible(m_rows.empty());
    m_empty->setParticipatesInLayout(m_rows.empty());
    m_count->setText(trp("apps.monitor.count", static_cast<long>(m_rows.size())));
    updateActions();
  }

  const Process* MonitorWindow::selected() const {
    const auto it = std::ranges::find_if(m_rows, [this](const Process& process) {
      return process.pid == m_selectedPid && process.start == m_selectedStart;
    });
    return it != m_rows.end() ? &*it : nullptr;
  }

  void MonitorWindow::select(std::size_t index) {
    if (index >= m_rows.size()) {
      return;
    }
    m_selectedPid = m_rows[index].pid;
    m_selectedStart = m_rows[index].start;
    m_message.clear();
    m_adapter->touch();
    if (m_list != nullptr) {
      m_list->notifyDataChanged();
    }
    updateActions();
    m_app.invalidate();
  }

  void MonitorWindow::updateActions() {
    if (m_selectedName == nullptr) {
      return;
    }
    const Process* process = selected();
    m_terminate->setEnabled(process != nullptr);
    m_kill->setEnabled(process != nullptr);
    m_kill->setVariant(process != nullptr ? ButtonVariant::Destructive : ButtonVariant::Outline);
    // El aviso de lo último que se hizo tapa los datos hasta elegir otro proceso.
    if (!m_message.empty()) {
      m_selectedName->setText(m_message);
      m_selectedName->setColor(colorSpecFromRole(m_messageIsError ? ColorRole::Error : ColorRole::OnSurface));
      m_selectedInfo->setText(" ");
      return;
    }
    m_selectedName->setColor(
        colorSpecFromRole(process != nullptr ? ColorRole::OnSurface : ColorRole::OnSurfaceVariant)
    );
    if (process == nullptr) {
      m_selectedName->setText(tr("apps.monitor.choose"));
      m_selectedInfo->setText(" ");
      return;
    }
    m_selectedName->setText(process->command.empty() ? process->name : process->command);
    std::string info = trp("apps.monitor.threads", process->threads);
    info += "  ·  " + tr("apps.monitor.parent", "pid", process->parent);
    if (const auto time = runningTime(*process)) {
      info += "  ·  " + tr("apps.monitor.running", "time", duration(*time));
    }
    if (process->state == 'T') {
      info += "  ·  " + tr("apps.monitor.stopped");
    } else if (process->state == 'Z') {
      info += "  ·  " + tr("apps.monitor.zombie");
    }
    m_selectedInfo->setText(info);
  }

  const std::string& MonitorWindow::iconFor(const Process& process) {
    // Los procesos hijos (pestañas del navegador…) cambian de nombre, pero no de ejecutable.
    const std::string program = programOf(process.command);
    const auto [it, added] = m_iconPaths.try_emplace(process.name + '\n' + program);
    if (added) {
      for (const std::string& name : {process.name, program}) {
        const auto icon = m_iconByProgram.find(StringUtils::toLower(name));
        if (it->second.empty() && icon != m_iconByProgram.end()) {
          it->second = m_icons.resolve(icon->second, static_cast<int>(kIconSize * 2.0F));
        }
      }
    }
    return it->second;
  }

  // ── Terminar y matar ───────────────────────────────────────────────────────────────────────────────

  void MonitorWindow::ask(int signal) {
    if (const Process* process = selected()) {
      m_confirm = Target{*process, signal};
      m_menuAt.reset();
      DeferredCall::callLater([this] { m_app.requestRebuild(); });
    }
  }

  void MonitorWindow::sendConfirmed() {
    if (!m_confirm) {
      return;
    }
    const Target target = *m_confirm;
    m_confirm.reset();
    m_app.requestRebuild();
    const std::string& name = target.process.name;
    switch (sendSignal(target.process, target.signal)) {
    case SignalResult::Sent:
      m_pending = Pending{target.process, std::chrono::steady_clock::now()};
      setMessage(tr("apps.monitor.result.sent", "name", name));
      return;
    case SignalResult::Gone:
      setMessage(tr("apps.monitor.result.closed", "name", name));
      readProcesses();
      return;
    case SignalResult::Failed:
      setMessage(tr("apps.monitor.result.failed", "name", name), true);
      return;
    case SignalResult::NotPermitted:
      break;
    }
    // De otro usuario: lo pide el sistema con su diálogo de contraseña.
    const auto escalator = process::resolvePrivilegeEscalator();
    if (!escalator) {
      setMessage(tr("apps.monitor.result.not-permitted", "name", name), true);
      return;
    }
    setMessage(tr("apps.monitor.result.authorizing", "name", name));
    process::RunCallbacks callbacks;
    callbacks.onExit = [this, alive = std::weak_ptr<int>(m_alive), target](const process::RunResult& result) {
      DeferredCall::callLater([this, alive, target, ok = static_cast<bool>(result)] {
        if (alive.expired()) {
          return;
        }
        if (ok) {
          m_pending = Pending{target.process, std::chrono::steady_clock::now()};
          setMessage(tr("apps.monitor.result.sent", "name", target.process.name));
        } else {
          setMessage(tr("apps.monitor.result.not-permitted", "name", target.process.name), true);
        }
      });
    };
    (void)process::runAsync(
        std::vector<std::string>{
            *escalator, "kill", target.signal == SIGKILL ? "-KILL" : "-TERM", std::to_string(target.process.pid)
        },
        std::move(callbacks)
    );
  }

  void MonitorWindow::watchPending() {
    if (!m_pending) {
      return;
    }
    if (!alive(m_pending->process)) {
      setMessage(tr("apps.monitor.result.closed", "name", m_pending->process.name));
      m_pending.reset();
      readProcesses();
    } else if (std::chrono::steady_clock::now() - m_pending->sentAt > kPatience) {
      setMessage(tr("apps.monitor.result.still-open", "name", m_pending->process.name), true);
      m_pending.reset();
    }
  }

  void MonitorWindow::setMessage(std::string message, bool error) {
    m_message = std::move(message);
    m_messageIsError = error;
    updateActions();
    m_app.invalidate();
  }

  std::unique_ptr<Node> MonitorWindow::buildMenu(float width, float height, float scale) {
    enum : std::int32_t { Terminate, Kill, CopyCommand, CopyPid };
    auto layer = ui::node({.width = width, .height = height, .zIndex = 20});
    layer->addChild(
        ui::inputArea({
            .acceptedButtons = InputArea::buttonMask({BTN_LEFT, BTN_RIGHT, BTN_MIDDLE}),
            .width = width,
            .height = height,
            // Solo una pulsación nueva lo cierra: la suelta del clic que lo abrió también llega aquí.
            .onPress = [this](const InputArea::PointerData& data) {
              if (data.pressed) {
                m_menuAt.reset();
                DeferredCall::callLater([this] { m_app.requestRebuild(); });
              }
            },
        })
    );
    std::vector<ContextMenuControlEntry> entries{
        {.id = Terminate, .label = tr("apps.monitor.terminate")},
        {.id = Kill, .label = tr("apps.monitor.kill")},
        {.separator = true},
        {.id = CopyCommand, .label = tr("apps.monitor.copy-command")},
        {.id = CopyPid, .label = tr("apps.monitor.copy-pid")},
    };
    Renderer* renderer = m_app.renderer();
    const float menuWidth = std::clamp(
        renderer != nullptr ? ContextMenuControl::preferredWidth(*renderer, entries, scale) : 0.0F, 200.0F * scale,
        360.0F * scale
    );
    const float menuHeight = ContextMenuControl::preferredHeight(entries, entries.size(), scale);
    const float x = std::clamp(m_menuAt->first, 4.0F, std::max(4.0F, width - menuWidth - 4.0F));
    const float y = std::clamp(m_menuAt->second, 4.0F, std::max(4.0F, height - menuHeight - 4.0F));
    layer->addChild(
        ui::box({
            .fill = colorSpecFromRole(ColorRole::SurfaceContainerHigh),
            .border = colorSpecFromRole(ColorRole::OutlineVariant),
            .borderWidth = Style::borderWidth,
            .width = menuWidth,
            .height = menuHeight,
            .configure = [x, y](Box& box) { box.setPosition(x, y); },
        })
    );
    auto menu = std::make_unique<ContextMenuControl>();
    menu->setContentScale(scale);
    menu->setMenuWidth(menuWidth);
    menu->setMaxVisible(entries.size());
    menu->setEntries(std::move(entries));
    menu->setRedrawCallback([this] { m_app.invalidate(); });
    menu->setOnActivate([this](const ContextMenuControlEntry& entry) {
      DeferredCall::callLater([this, id = entry.id] {
        m_menuAt.reset();
        m_app.requestRebuild();
        const Process* process = selected();
        if (process == nullptr) {
          return;
        }
        if (id == Terminate || id == Kill) {
          ask(id == Kill ? SIGKILL : SIGTERM);
        } else {
          m_app.clipboard().setClipboardText(
              id == CopyPid                  ? std::to_string(process->pid)
                  : process->command.empty() ? process->name
                                             : process->command
          );
        }
      });
    });
    menu->setPosition(x, y);
    menu->setSize(menuWidth, menuHeight);
    layer->addChild(std::move(menu));
    return layer;
  }

  std::unique_ptr<Node> MonitorWindow::buildConfirm(float width, float height, float scale) {
    const Process& process = m_confirm->process;
    const bool kill = m_confirm->signal == SIGKILL;
    const auto close = [this] {
      m_confirm.reset();
      DeferredCall::callLater([this] { m_app.requestRebuild(); });
    };
    auto overlay = ui::node({.width = width, .height = height, .zIndex = 30});
    overlay->addChild(
        ui::inputArea({
            .width = width,
            .height = height,
            .onClick = [close](const InputArea::PointerData&) { close(); },
        })
    );
    overlay->addChild(ui::box({.fill = colorSpecFromRole(ColorRole::Scrim, 0.45F), .width = width, .height = height}));
    const float boxWidth = std::min(440.0F * scale, width - 32.0F);
    auto box = ui::column({
        .align = FlexAlign::Stretch,
        .gap = Style::spaceMd * scale,
        .padding = Style::spaceLg * scale,
        .fill = colorSpecFromRole(ColorRole::SurfaceContainerHigh),
        .border = colorSpecFromRole(ColorRole::Primary),
        .borderWidth = Style::borderWidth,
        .minWidth = boxWidth,
        .maxWidth = boxWidth,
    });
    const auto paragraph = [&](std::string value, ColorRole role, float size, FontWeight weight) {
      box->addChild(
          ui::label({
              .text = std::move(value),
              .fontSize = size * scale,
              .fontWeight = weight,
              .color = colorSpecFromRole(role),
              .maxWidth = boxWidth - 2.0F * (Style::spaceLg + Style::borderWidth) * scale,
              .maxLines = 5,
          })
      );
    };
    paragraph(
        tr(kill ? "apps.monitor.confirm.kill" : "apps.monitor.confirm.terminate", "name", process.name, "pid",
           process.pid),
        ColorRole::OnSurface, Style::fontSizeTitle, FontWeight::SemiBold
    );
    paragraph(
        tr(kill ? "apps.monitor.confirm.kill-body" : "apps.monitor.confirm.terminate-body"),
        ColorRole::OnSurfaceVariant, Style::fontSizeBody, FontWeight::Normal
    );
    if (critical(process)) {
      paragraph(tr("apps.monitor.confirm.critical"), ColorRole::Error, Style::fontSizeBody, FontWeight::SemiBold);
    }
    if (process.uid != ::getuid()) {
      paragraph(
          tr("apps.monitor.confirm.other-user", "user", process.user), ColorRole::OnSurfaceVariant, Style::fontSizeBody,
          FontWeight::Normal
      );
    }
    box->addChild(
        ui::row(
            {.align = FlexAlign::Center, .justify = FlexJustify::End, .gap = Style::spaceSm * scale},
            ui::button({.text = tr("apps.monitor.cancel"), .variant = ButtonVariant::Ghost, .onClick = close}),
            ui::button({
                .text = tr(kill ? "apps.monitor.kill" : "apps.monitor.terminate"),
                .variant = kill ? ButtonVariant::Destructive : ButtonVariant::Primary,
                .onClick = [this] { DeferredCall::callLater([this] { sendConfirmed(); }); },
            })
        )
    );
    if (Renderer* renderer = m_app.renderer(); renderer != nullptr) {
      box->layout(*renderer);
    }
    box->setPosition(std::round((width - box->width()) * 0.5F), std::round((height - box->height()) * 0.5F));
    overlay->addChild(std::move(box));
    return overlay;
  }

  // ── Teclado ────────────────────────────────────────────────────────────────────────────────────────

  bool MonitorWindow::onKey(const KeyboardEvent& event) {
    if (!event.pressed || event.preedit) {
      return false;
    }
    const bool ctrl = (event.modifiers & KeyMod::Ctrl) != 0;
    const bool shift = (event.modifiers & KeyMod::Shift) != 0;
    const auto is = [&](std::uint32_t sym) { return event.sym == sym; };

    if (m_confirm) {
      if (is(XKB_KEY_Escape)) {
        m_confirm.reset();
        m_app.requestRebuild();
      } else if ((is(XKB_KEY_Return) || is(XKB_KEY_KP_Enter)) && !event.repeat) {
        sendConfirmed();
      }
      return true;
    }
    if (m_menuAt) {
      if (is(XKB_KEY_Escape)) {
        m_menuAt.reset();
        m_app.requestRebuild();
      }
      return true;
    }
    if (ctrl && (is(XKB_KEY_q) || is(XKB_KEY_w))) {
      close();
      return true;
    }
    if (ctrl && (is(XKB_KEY_1) || is(XKB_KEY_2))) {
      show(is(XKB_KEY_1) ? View::Overview : View::Processes);
      return true;
    }
    if (ctrl && is(XKB_KEY_f)) {
      if (m_view != View::Processes) {
        show(View::Processes);
      }
      m_focusSearch = true;
      m_app.requestRebuild();
      return true;
    }
    if (m_view != View::Processes) {
      return false;
    }
    if (is(XKB_KEY_Escape)) {
      if (m_query.empty()) {
        return false;
      }
      m_query.clear();
      m_app.requestRebuild();
      return true;
    }
    if (is(XKB_KEY_Up) || is(XKB_KEY_Down)) {
      if (m_rows.empty()) {
        return true;
      }
      const Process* process = selected();
      const auto last = static_cast<std::ptrdiff_t>(m_rows.size()) - 1;
      const std::ptrdiff_t from = process != nullptr ? process - m_rows.data() : (is(XKB_KEY_Down) ? -1 : last + 1);
      const auto to = static_cast<std::size_t>(std::clamp<std::ptrdiff_t>(from + (is(XKB_KEY_Down) ? 1 : -1), 0, last));
      select(to);
      m_list->scrollToIndex(to);
      return true;
    }
    // Con el cursor en la búsqueda, Supr borra texto.
    const bool typing = m_search != nullptr && m_search->inputArea()->focused() && !m_query.empty();
    if (is(XKB_KEY_Delete) && !typing && selected() != nullptr) {
      ask(shift ? SIGKILL : SIGTERM);
      return true;
    }
    return false;
  }

} // namespace okaru::monitor

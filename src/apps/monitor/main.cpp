// OKARU: okaru-monitor, el monitor del sistema de OKARU.
#include "apps/common/okaru_app.h"
#include "apps/monitor/monitor_window.h"

#include <clocale>
#include <string_view>

int main(int argc, char** argv) {
  // --daemon: arrancar oculto (la shell lo precarga al iniciar la sesión). Si ya hay uno, no se muestra.
  const bool daemon = argc > 1 && std::string_view(argv[1]) == "--daemon";
  if (!okaru::apps::claimSingleInstance("okaru-monitor", !daemon)) {
    return 0;
  }
  std::setlocale(LC_ALL, "");
  std::setlocale(LC_NUMERIC, "C"); // el UI espera '.' internamente

  okaru::apps::OkaruApp app({
      .appId = "dev.okaru.Monitor",
      .dataName = "monitor",
      .titleKey = "apps.monitor.title",
      .width = 960.0F,
      .height = 700.0F,
      .minWidth = 640.0F,
      .minHeight = 440.0F,
      .resident = true,
      .startHidden = daemon,
  });
  okaru::monitor::MonitorWindow window(app, !daemon);
  return app.run();
}

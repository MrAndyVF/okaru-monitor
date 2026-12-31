// OKARU: okaru-monitor, el monitor del sistema de OKARU.
#include "apps/common/okaru_app.h"
#include "apps/monitor/monitor_window.h"

#include <clocale>

int main() {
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
  });
  okaru::monitor::MonitorWindow window(app);
  return app.run();
}

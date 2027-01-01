# okaru-monitor

**English** · [Español](#español)

The system monitor of [OKARU](https://github.com/MrAndyVF/okaru) (郁), with the shell's look and theme.

- **Overview**: CPU, memory, GPU, network, each core and the disks, with the last minute of history. OKARU keeps it loaded and hidden from
  login, so it opens at once with its graphs already filled (on a laptop it stops measuring while hidden).
- **Processes**: search, filter (yours, your apps or all) and sort them; terminate one or kill it if it does not respond.
  Other users' processes ask for your password.

| Key | Action |
| --- | --- |
| `Ctrl+1` / `Ctrl+2` | Overview / Processes |
| `Ctrl+F` | Search |
| `↑` / `↓` | Choose a process |
| `Del` / `Shift+Del` | Terminate / Kill |

## Install

It ships in OKARU's pacman repository `[okaru]` (set up by OKARU's installer):

```sh
sudo pacman -S okaru-monitor
```

## Build

It builds against OKARU's shared core, provided by the `okaru-core` package:

```sh
meson setup build && meson compile -C build
meson test -C build
# Run it with the translations from this repository:
OKARU_APPS_DIR=$PWD/apps ./build/okaru-monitor
```

Translations live in `apps/monitor/translations/` (English and Spanish).

## License

MIT.

---

## Español

El monitor del sistema de [OKARU](https://github.com/MrAndyVF/okaru) (郁), con el aspecto y el tema de la shell.

- **Resumen**: CPU, memoria, GPU, red, cada núcleo y los discos, con el último minuto de historial. OKARU la deja cargada y
  oculta al iniciar sesión: abre al instante con los gráficos ya llenos (en un portátil no mide mientras está oculta).
- **Procesos**: búscalos, fíltralos (los tuyos, tus apps o todos) y ordénalos; termina uno o mátalo si no responde. Los
  de otros usuarios piden tu contraseña.

| Tecla | Acción |
| --- | --- |
| `Ctrl+1` / `Ctrl+2` | Resumen / Procesos |
| `Ctrl+F` | Buscar |
| `↑` / `↓` | Elegir un proceso |
| `Supr` / `Mayús+Supr` | Terminar / Matar |

### Instalar

Viene en el repositorio pacman de OKARU, `[okaru]` (lo configura el instalador de OKARU):

```sh
sudo pacman -S okaru-monitor
```

### Compilar

Se compila contra el núcleo compartido de OKARU, que trae el paquete `okaru-core`:

```sh
meson setup build && meson compile -C build
meson test -C build
# Ejecutarla con las traducciones de este repositorio:
OKARU_APPS_DIR=$PWD/apps ./build/okaru-monitor
```

Las traducciones están en `apps/monitor/translations/` (inglés y español).

### Licencia

MIT.

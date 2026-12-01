# Dev box (ESP-IDF + Claude Code in Docker)

One container with **ESP-IDF v5.5.2** and **Claude Code**, meant for a headless
Linux build server with the board plugged in over USB. It runs
`claude remote-control`, so you drive it from the Claude app or claude.ai/code,
and Claude can build and flash from inside it.

Why one container and not two: Claude needs `idf.py` and the serial port in the
same place. Splitting them means an SSH server inside the IDF container (or the
Docker socket, which is root on the host) for no gain in isolation.

## What persists

| Where | What | Lifetime |
|---|---|---|
| `WORKSPACE` (default: this repo) → `/workspace` | the code | your checkout on the host |
| volume `magicmaker_claude-config` → `~/.claude` | Claude login, settings, trusted folders, history | survives rebuilds |
| volume `magicmaker_build-cache` → `~/.cache` | ccache + IDF component downloads | safe to delete |
| image | IDF 5.5.2 toolchain, Claude Code binary | rebuilt with `docker compose build` |

The IDF tools are baked into the image (pinned), not in a volume, so a toolchain
can't drift away from the version the image says.

## First run

On the host, in this folder:

```bash
cp .env.example .env
id -u; id -g; getent group dialout     # put these in .env if not 1000/1000/20
docker compose build
```

Log in once, interactively. **Use your personal claude.ai account** (Remote
Control needs a claude.ai Pro/Max login; API keys and `setup-token` tokens are
refused). Answer "yes" when it asks to trust `/workspace`.

```bash
docker compose run --rm devbox claude
#   /login  -> open the URL on any device, paste the code back
#   /exit
```

Start the server, then attach once to answer its first-run prompts
("Enable Remote Control?" and spawn mode; pick same-dir):

```bash
docker compose up -d
docker attach magicmaker-devbox
#   answer the prompts, then detach with Ctrl-P Ctrl-Q (NOT Ctrl-C, which stops it)
```

The machine now shows up in the Claude app as "Tavern MagicMaker" (`RC_NAME`).

## Checks

```bash
docker compose logs -f devbox                          # server output
docker exec -it magicmaker-devbox bash                 # a shell with idf.py ready
docker exec magicmaker-devbox ls -l /dev/ttyACM0
docker exec magicmaker-devbox esptool.py --port /dev/ttyACM0 chip_id
docker exec magicmaker-devbox idf.py -C firmware build
```

Flashing uses `ESPPORT` (default `/dev/ttyACM0`): `idf.py -C firmware flash`.

## Notes

- **USB.** The ESP32-S3's native USB-Serial/JTAG re-enumerates on every reset, so
  the container gets all of `/dev` plus a cgroup rule for char major 166
  (ttyACM) and 188 (ttyUSB), not a fixed `devices:` entry that would go stale.
- **Limits.** Capped at 6 cores (`cpuset`, so `nproc` = 6 and builds size
  themselves to it) and 10 GB RAM, leaving the host usable. Change in `.env`.
- **Restarts.** `restart: unless-stopped`. Remote Control exits after about
  10 minutes without network; Docker restarts it.
- **Re-login.** If the server log says it needs auth, repeat the
  `docker compose run --rm devbox claude` → `/login` step.
- **Claude updates.** The binary is in the image; it self-updates inside a
  running container, and `docker compose build --pull --no-cache` gets a fresh one.
- **Other IDF version.** `IDF_VERSION=v5.5.4` in `.env`, then rebuild.

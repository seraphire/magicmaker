# MagicMaker dev box: ESP-IDF + Claude Code in one container.
# See devbox/README.md for first-run steps.

# Pin to the IDF the firmware is built and tested with (firmware/dependencies.lock
# on feature/v2 says 5.5.2). Do not use :latest, which tracks IDF 6.x.
ARG IDF_VERSION=v5.5.2
FROM espressif/idf:${IDF_VERSION}

ARG USERNAME=dev
ARG UID=1000
ARG GID=1000
# Host group that owns /dev/ttyACM* (dialout is 20 on Ubuntu). Must match the host.
ARG DIALOUT_GID=20

SHELL ["/bin/bash", "-o", "pipefail", "-c"]
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ccache curl ffmpeg git less nano openssh-client procps ripgrep sudo tmux usbutils \
 && rm -rf /var/lib/apt/lists/*

# PowerShell, so the repo's tools/*.ps1 (release.ps1, make-pack.ps1,
# build-audio.ps1 - which also wants the ffmpeg above) run here as they do on
# Windows, instead of being kept in two languages. Microsoft's apt repo for the
# base image's Ubuntu release.
RUN . /etc/os-release \
 && curl -fsSL -o /tmp/msprod.deb \
      "https://packages.microsoft.com/config/ubuntu/${VERSION_ID}/packages-microsoft-prod.deb" \
 && dpkg -i /tmp/msprod.deb && rm /tmp/msprod.deb \
 && apt-get update \
 && apt-get install -y --no-install-recommends powershell \
 && rm -rf /var/lib/apt/lists/* \
 && pwsh -NoLogo -NoProfile -Command '$PSVersionTable.PSVersion.ToString()'

# Non-root user whose UID matches the host user, so files written into the
# bind-mounted repo stay owned by you on Tavern. Ubuntu 24.04 images ship a
# default "ubuntu" user on UID 1000; remove it first.
RUN (userdel -r ubuntu 2>/dev/null || true) \
 && (getent group ${GID} >/dev/null || groupadd -g ${GID} ${USERNAME}) \
 && (getent group ${DIALOUT_GID} >/dev/null || groupadd -g ${DIALOUT_GID} hostdialout) \
 && useradd -m -s /bin/bash -u ${UID} -g ${GID} -G $(getent group ${DIALOUT_GID} | cut -d: -f1) ${USERNAME} \
 && git config --system --add safe.directory '*'

# Volume mount points, created here so named volumes inherit the dev user's ownership.
RUN mkdir -p /home/${USERNAME}/.claude /home/${USERNAME}/.cache /workspace \
 && chown -R ${UID}:${GID} /home/${USERNAME} /workspace

USER ${USERNAME}
WORKDIR /home/${USERNAME}

# Claude Code, native installer -> ~/.local/bin/claude
RUN curl -fsSL https://claude.ai/install.sh | bash \
 && ~/.local/bin/claude --version

ENV PATH=/home/${USERNAME}/.local/bin:${PATH} \
    # Keeps credentials AND .claude.json (onboarding, trusted folders) in the
    # one persisted volume. Without it, .claude.json lives in ~ and is lost on rebuild.
    CLAUDE_CONFIG_DIR=/home/${USERNAME}/.claude \
    IDF_CCACHE_ENABLE=1 \
    CCACHE_DIR=/home/${USERNAME}/.cache/ccache \
    CCACHE_MAXSIZE=10G \
    IDF_COMPONENT_CACHE_PATH=/home/${USERNAME}/.cache/Espressif/ComponentManager

WORKDIR /workspace

# The base image's entrypoint (/opt/esp/entrypoint.sh) sources IDF's export.sh
# and then execs the command, so claude and every shell it spawns have idf.py on PATH.
CMD ["bash"]

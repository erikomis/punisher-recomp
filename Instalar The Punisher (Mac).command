#!/bin/bash
# Duplo clique no Finder para abrir o Instalador Gráfico do The Punisher (macOS)
cd "$(dirname "$0")"
export PATH="/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin"
exec python3 installer/punisher_installer.py

#!/usr/bin/env sh
set -eu
geode sdk install-binaries -p android64
geode build -p android64

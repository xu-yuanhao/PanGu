#!/bin/bash
# Run in iTerm2, outside tmux. Match the dependencies of Apple CI.
set -eu
cd "$(dirname "$0")/../.."
if ! command -v brew >/dev/null; then
    echo 'Homebrew is required. See .github/workflows/apple-acceptance.yml.' >&2
    exit 1
fi
missing=""
for package in cmake pkgconf curl libuv utf8proc sqlite libyaml libgit2 ripgrep fd; do
    if ! brew list --versions "$package" >/dev/null 2>&1; then
        missing="$missing $package"
    fi
done
if [ -n "$missing" ]; then
    echo "Missing build dependencies. Run: brew install$missing"
    echo "Then run: bash '$PWD/tests/tui/desktop-mac.sh'"
    exit 1
fi
export PKG_CONFIG_PATH="$(brew --prefix curl)/lib/pkgconfig:$(brew --prefix sqlite)/lib/pkgconfig:$(brew --prefix)/lib/pkgconfig"
export CMAKE_PREFIX_PATH="$(brew --prefix curl):$(brew --prefix sqlite)"
cmake -S . -B build/u07 -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Debug \
    -DPANGU_BUILD_AGENT=ON -DPANGU_BUILD_SERVICES=ON -DPANGU_BUILD_TUI=ON
cmake --build build/u07 --parallel 3 --target pangu_agent_cli pangu_services_ui_demo pangu_tui_session_test
exec python3 tests/tui/desktop.py build/u07

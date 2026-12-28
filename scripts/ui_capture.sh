#!/bin/bash
# Draws fixed UI scenes off screen and reports frame times.
#   scripts/ui_capture.sh [output-dir] [binary]
# Uses a throwaway GREENCODE_HOME, so real threads and settings are never read.
set -euo pipefail
cd "$(dirname "$0")/.."
out=${1:-build/ui-capture}
bin=${2:-build/release/greencode}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$out" "$work/sample-app"
app="$work/sample-app"
git -C "$app" init -q -b fix/session-restore
mkdir -p "$app/src/core" "$app/tests"
cat > "$app/src/core/session.cpp" <<'CPP'
#include "session.hpp"

#include <filesystem>
#include <fstream>

namespace app {

// Writes the thread list for the next launch.
bool SessionStore::save(const Snapshot& snapshot) {
    std::ofstream out(path_);
    out << snapshot.to_json();
    return true;
}

Snapshot SessionStore::load() const {
    std::ifstream in(path_);
    return Snapshot::from_json(in);
}

}  // namespace app
CPP
git -C "$app" add . && git -C "$app" -c user.name=sample -c user.email=sample@example.invalid commit -qm init
python3 - "$app/src/core/session.cpp" <<'PY'
import sys
path = sys.argv[1]
text = open(path).read()
text = text.replace("""    std::ofstream out(path_);
    out << snapshot.to_json();
    return true;
""", """    const auto next = path_.string() + ".tmp";
    std::ofstream out(next);
    out << snapshot.to_json();
    out.close();
    if (!out) return false;
    std::filesystem::rename(next, path_);
    return true;
""")
open(path, "w").write(text)
PY
printf '#include "session.hpp"\n\nTEST(save_survives_a_crash) {\n    EXPECT_TRUE(store.load().complete());\n}\n' > "$app/tests/session_tests.cpp"
now=$(($(date +%s) * 1000))

shoot() {  # scene theme [width]
  local home="$work/home-$1-$2" name="$1-$2${3:+-$3}"
  mkdir -p "$home"
  printf 'theme = "%s"\nui_language = "%s"\n' "$2" "${UI_LANG:-en}" > "$home/config.toml"
  cat > "$home/quota-cache.json" <<JSON
{"anthropic":{"planName":"Max","fetchedMs":$now,"limits":[{"label":"5h","remainingPct":62,"windowSecs":18000},{"label":"Weekly","remainingPct":78,"windowSecs":604800}]},
 "google":{"fetchedMs":$now,"limits":[{"label":"5h","remainingPct":95,"windowSecs":18000},{"label":"Weekly","remainingPct":71,"windowSecs":604800}]},
 "openai":{"planName":"Pro","fetchedMs":$now,"limits":[{"label":"5h","remainingPct":88,"windowSecs":18000},{"label":"Weekly","remainingPct":54,"windowSecs":604800}]}}
JSON
  printf '%-18s ' "$name"
  GREENCODE_HOME="$home" GREENCODE_CAPTURE_SCENE="$1" GREENCODE_DUMP_FRAME="$out/$name.png" GREENCODE_CAPTURE_WIDTH="${3:-1440}" \
    perl -e 'alarm 20; exec @ARGV' "$bin" --cwd "$work/sample-app"  # macOS has no timeout(1)
}
for theme in dark light; do
  for scene in new sent prose tools worked working done failed review edit; do shoot "$scene" "$theme"; done
  shoot working "$theme" 760
  shoot review "$theme" 760
done

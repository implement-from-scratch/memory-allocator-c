#!/bin/sh
# Install the tools that `make check` uses, at the versions CI uses, and
# install the pre-commit hook. Alternatively, use the Dockerfile
# (`make docker-check`, or open the repository in a dev container).
set -eu

case "$(uname -s)" in
    Linux)
        sudo apt-get update
        sudo apt-get install -y build-essential clang cppcheck valgrind pipx
        ;;
    Darwin)
        # valgrind does not run on recent macOS; use the Dockerfile for it.
        brew install cppcheck pipx
        ;;
    *)
        echo "Unsupported system: $(uname -s)" >&2
        exit 1
        ;;
esac

# The same clang-format version as CI, so formatting never differs.
pipx install --force clang-format==18.1.8

if [ -d .git ]; then
    cp scripts/pre-commit .git/hooks/pre-commit
    chmod +x .git/hooks/pre-commit
    echo "Installed the pre-commit hook (runs format-check, lint, build, test)."
fi
echo "Setup complete."

# Project Structure

This repository follows a standard layout inspired by `mysql-mcp-server`
and modern C++ projects.

## Directory Layout

- **`src/`**: Source code (`.cc` files) for the MySQL plugin and related logic.
- **`include/`**: Header files (`.h` files) defining interfaces and data structures.
- **`sql/`**: SQL scripts for installation, testing, and schema definitions.
- **`docs/`**: Documentation files, including benchmark results and guides.
- **`tasks/`**: Agent planning defaults (`PLANNING.md`), active `todo.md`, and `lessons.md`.
- **`examples/`**: Example datasets and demo scripts (e.g., `stanford50d`).
- **`scripts/`**: Build, test, benchmark and release scripts.
- **`tests/`**: Standalone unit tests (option and GTID parsing, benchmark tooling).
- **`release/`**: Release notes, checklists and status records of shipped releases.
- **`cmake/`**: (Optional) Additional CMake modules.
- **`build/`**: (Generated) Build artifacts.

## Key Files

- `CMakeLists.txt`: Build configuration for CMake.
- `Makefile`: simplified build commands (`make`, `make clean`).
- `CHANGELOG.md`: Version history and notable changes.

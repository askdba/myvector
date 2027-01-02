# Lessons learned

After user corrections, failed CI, or repeated mistakes, add a short entry here.
**Review at session start** when working on this repository.

Newest entries first.

---

## Template

| Date | Area | Pattern | Rule to apply |
| :--- | :--- | :--- | :--- |
| YYYY-MM-DD | e.g. lint | e.g. prefer full word `repository` in docs | Run terminology check on new docs |

---

## Log

| 2026-10-06 | Build scripts / parallel | Ran `build-component-9.7-docker.sh` and `build-component-26.7-docker.sh` in parallel from one repo copy; they share the `build-comp-aarch64/` working dir and the `dist/` output, so they clobbered each other and one artifact went missing despite exit 0. | Build version-specific component artifacts **sequentially**, `rm -rf build-comp-aarch64` (root-owned: via `docker run --rm -v ... alpine rm -rf`) between versions. One repo copy builds one version at a time; use separate copies to parallelize. |
| 2026-10-05 | Plans / storage | The #133 plan (host mysqld for myvectorbench) left the tarball cache, datadirs and results paths to code defaults, and the user had to say "use data file system" before approving. | Any plan that downloads, builds, or runs a server names its `/data` paths up front (cache, datadir/index dir, tmpdir, results) and verifies `df /` is unchanged afterwards. |
| 2026-10-04 | Commands for the user | A ~190-char `cd /abs/path && A=… B=… docker compose …` line, given to the user to paste, was cut at the terminal wrap twice; the partial command ran and was rejected. | Commands for the user to paste: one short line (about 80 characters at most), relative paths, no `cd … &&` prefix or chained inline env vars; otherwise several short commands or a script file run with one short line. |
| 2026-10-04 | Dev host / demos | Told the user to "open http://localhost:8080" for a demo on the remote OCI dev host after binding it to 127.0.0.1; their browser is on their own machine, so it can't reach it. | When a service on the dev host must be viewed, give the SSH tunnel (`ssh -N -L 8080:127.0.0.1:8080 <host>`) or the VS Code port forward. Keep localhost-only binding as the repo default; ask before binding to 0.0.0.0. |
| 2026-09-26 | Build scripts / worktrees | `scripts/build-*-docker.sh` bind-mount the repo as `/workspace` and run git there. In a `git worktree`, `.git` is a file pointing at a host path the container can't see. From that cwd even `git config --global --add safe.directory ...` fails with `fatal: not a git repository: .../.git/worktrees/<name>` (exit 128), and `set -e` aborts the build right after "Cloning MySQL source". | Fixed in #398 (`git -C / config --global ...`): the build scripts now work from a worktree, no plain copy needed. In a container that mounts the checkout, run git with `-C <the tree it is about>` (or `-C /`), never from the mounted checkout's working directory; `scripts/test-build-scripts-worktree.sh` checks the build scripts for it. |
| 2026-03-20 | Super-linter / CI | `github/super-linter@v6` runs **actionlint** + **zizmor** (+ many other linters); zizmor/config drift caused repeated CI failures vs local `actionlint`. | **PR lint** uses the **official actionlint download script** + `./actionlint -color` (no Docker). `actionlint -shellcheck` alone is invalid in v1.7+ (needs a path). Optional: **zizmor** with `.github/linters/zizmor.yaml`. Verify locally before push. |

<!-- Add rows above this line -->

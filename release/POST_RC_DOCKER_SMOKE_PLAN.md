# Post-RC: pull published images and run smoke tests

## Next step after CI checks complete

Use this sequence so published images are validated the same way you expect in production.

1. **Wait** until all required GitHub Actions checks on the release PR/branch are **green** (including **Lint Code Base** and **MyVector CI**).
2. **Confirm images exist on GHCR** — PR workflows **build** in CI but **do not push** images. To smoke-test **pulled** images from the registry, a **`v*`** tag (or release) must have run **Publish Docker Image** successfully. Check that workflow is green and tags appear under the [GHCR package](https://github.com/askdba/myvector/pkgs/container/myvector).
3. **Log in to GHCR** if needed (`docker login ghcr.io`).
4. **Pull and smoke each published tag** from the repository root. The images of a release
   candidate carry its git tag as a suffix (`mysql8.4-v1.26.12-rc1`); the public tags stay on
   the last final release until the final tag. So for a release candidate pass the suffix,
   or the script tests the previous final release:

   ```bash
   TAG_SUFFIX=-v1.26.12-rc1 ./scripts/smoke-published-images.sh   # release candidate: -<git tag>
   ./scripts/smoke-published-images.sh                            # final release
   ```

   Optional heavier check: add `MYVECTOR_SMOKE_STANFORD=1` in front of either command.

5. **Record** results in `release/RC1_STATUS_v<version>.md` (or your release tracker).

If you only need to confirm **CI’s in-workflow** Docker build (no pull from GHCR), rely on the **Publish Docker Image** job logs — that is not a substitute for step 4 on real registry artifacts.

---

Use the sections below for details, tags, and optional **online updates** tests.

## 1) When images are available on GHCR

Images are **pushed** only for `v*` release tags. Pushing the tag runs `release.yml`, whose
`publish-images` job dispatches `.github/workflows/docker-publish.yml` on the tag once the
release is created. If that job did not start the publish (check the **Publish Docker Image**
runs), start it by hand: `gh workflow run docker-publish.yml --ref <tag>`. The workflow refuses
to publish from a branch or a non-version tag.

**Pull requests** still build and smoke-test images inside CI, but they **do not** push to `ghcr.io`. If you only merged the RC PR without tagging, pull the images **after** you push the release tag and its publish run has finished.

Tags published (multi-arch `linux/amd64`, `linux/arm64`):

| Matrix row   | Image tag |
| :----------- | :-------- |
| MySQL 8.0.46 | `ghcr.io/askdba/myvector:mysql8.0` |
| MySQL 8.4.13 | `ghcr.io/askdba/myvector:mysql8.4` |
| MySQL 9.7.4  | `ghcr.io/askdba/myvector:mysql9.7` |
| MySQL 8.4.13 (component) | `ghcr.io/askdba/myvector:mysql8.4-component` |
| MySQL 9.7.4 (component) | `ghcr.io/askdba/myvector:mysql9.7-component` |
| MySQL 26.10.0 (component only) | `ghcr.io/askdba/myvector:mysql26.10` |

Each row is also pushed under its exact release (`mysql8.4.13`, `mysql8.4.13-component`,
`mysql26.10.0`, ...). The MySQL 8.0 build of a final release also receives
`ghcr.io/askdba/myvector:latest`.

A release-candidate tag (`v1.26.12-rc1`) pushes none of the tags above. Its images are the
same names with `-<git tag>` at the end, for example
`ghcr.io/askdba/myvector:mysql8.4-v1.26.12-rc1` and
`ghcr.io/askdba/myvector:mysql26.10-v1.26.12-rc1`, and there is no `latest` for it.

## 2) Prerequisites

- Docker running (Desktop on macOS is fine).
- Log in to GHCR if the package is private:

  ```bash
  echo "$GITHUB_TOKEN" | docker login ghcr.io -u USERNAME --password-stdin
  ```

- On Apple Silicon, Docker usually pulls the correct arch; to force a platform:

  ```bash
  export DOCKER_DEFAULT_PLATFORM=linux/arm64   # or linux/amd64
  ```

## 3) Automated smoke (recommended)

From the repository root, after images are pushed. For a release candidate:

```bash
TAG_SUFFIX=-v1.26.12-rc1 ./scripts/smoke-published-images.sh
```

`TAG_SUFFIX` is `-` followed by the git tag. Without it the script pulls the public tags,
which after a release-candidate tag are still the images of the previous final release.
For a final release:

```bash
./scripts/smoke-published-images.sh
```

Optional: heavier Stanford subset load (the script runs it on the `mysql8.0` and `mysql8.4` plugin images only):

```bash
MYVECTOR_SMOKE_STANFORD=1 ./scripts/smoke-published-images.sh
MYVECTOR_SMOKE_STANFORD=1 TAG_SUFFIX=-v1.26.12-rc1 ./scripts/smoke-published-images.sh
```

## 4) Manual smoke (same checks as CI “Smoke test README examples”)

For each tag you care about (for a release candidate, add `-<git tag>` to the image tag:
`mysql8.4-v1.26.12-rc1`):

```bash
docker pull ghcr.io/askdba/myvector:mysql8.4
MYSQL_ROOT_PASSWORD=myvector MYSQL_DATABASE=vectordb \
  bash scripts/smoke-readme.sh ghcr.io/askdba/myvector:mysql8.4
```

Repeat for `mysql8.0`, `mysql9.7`, `mysql8.4-component`, `mysql9.7-component` and `mysql26.10`.

## 5) Online index updates (optional, longer)

Documented in `docs/ONLINE_INDEX_UPDATES.md`. Default script targets 8.4:

```bash
./scripts/test-online-updates.sh ghcr.io/askdba/myvector:mysql8.4
./scripts/test-online-updates.sh ghcr.io/askdba/myvector:mysql8.4-v1.26.12-rc1   # release candidate
```

Run against other tags only if you need binlog/online coverage on those MySQL lines.

## 6) Pass / fail criteria

- **Pass:** `smoke-readme.sh` completes for each pulled tag (plugin load, UDFs, sample queries).
- **Fail:** container exits early, UDF timeout, or SQL errors — capture `docker logs` for the container name printed by the script.

## 7) Record for RC sign-off

- Note commit or tag that produced the images.
- List tags smoke-tested and pass/fail.
- Attach or link CI run URL for the publish workflow.

ARG MYSQL_VERSION=8.0
FROM mysql:${MYSQL_VERSION}
ARG TARGETARCH

# Copy the MyVector plugin and installation script
# MySQL images use /usr/lib64/mysql/plugin on some distros.
COPY myvector-${TARGETARCH}.so /usr/lib/mysql/plugin/myvector.so
RUN if [ -d /usr/lib64/mysql/plugin ]; then \
      cp /usr/lib/mysql/plugin/myvector.so /usr/lib64/mysql/plugin/; \
    fi
COPY myvectorplugin.sql /docker-entrypoint-initdb.d/
# First-start setup: a usable index directory and a myvector.cnf, so that an index
# can be built on a fresh container (see the script). The name makes it run directly
# after myvectorplugin.sql; it must not be executable, the entrypoint sources it.
COPY scripts/docker/myvector-initdb.sh /docker-entrypoint-initdb.d/myvectorplugin.sql.setup.sh
RUN chmod 644 /docker-entrypoint-initdb.d/myvectorplugin.sql.setup.sh

# checkov:skip=CKV_DOCKER_3:MySQL entrypoint needs root for initialization
HEALTHCHECK --interval=30s --timeout=5s --retries=5 CMD \
  if [ -n "$MYSQL_RANDOM_ROOT_PASSWORD" ] && [ -z "${MYSQL_ROOT_PASSWORD:-}" ]; then exit 0; fi; \
  if [ -n "${MYSQL_ROOT_PASSWORD:-}" ]; then mysqladmin ping -uroot -p"$MYSQL_ROOT_PASSWORD" --silent; \
  else mysqladmin ping -uroot --silent; fi

# The rest will be handled by the default MySQL entrypoint

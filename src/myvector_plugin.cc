/*  Copyright (c) 2024 - p3io.in / shiyer22@gmail.com */
/*
   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is also distributed with certain software (including
   but not limited to OpenSSL) that is licensed under separate terms,
   as designated in a particular file or component or in included license
   documentation.  The authors of MySQL hereby grant you an additional
   permission to link the program and your derivative works with the
   separately licensed software that they have included with MySQL.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA
*/
#include <ctype.h>
#include <mysql.h>
#include <mysql/components/component_implementation.h>
#include <mysql/components/my_service.h>
#include <mysql/components/services/dynamic_privilege.h>
#include <mysql/components/services/mysql_current_thread_reader.h>
#include <mysql/components/services/mysql_string.h>
#include <mysql/components/services/security_context.h>
#include <mysql/components/services/udf_metadata.h>
#include <mysql/plugin.h>
#include <mysql/plugin_audit.h>
#include <mysql/service_my_plugin_log.h>
#include <mysql/service_mysql_alloc.h>
#include <mysql/service_plugin_registry.h>
#include <mysql/status_var.h>
#include <mysql_version.h>

#include <cstring>
#include <exception>
#include <string>
#include <thread>

extern REQUIRES_SERVICE_PLACEHOLDER(mysql_udf_metadata);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_string_converter);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_string_factory);

SERVICE_TYPE(registry) * h_registry = nullptr;

my_service<SERVICE_TYPE(mysql_udf_metadata)>* h_udf_metadata_service = nullptr;

#include "my_inttypes.h"
#include "my_thread.h"
#include "myvector.h"
#include "myvector_log.h"
#include "myvector_version.h"

MYSQL_PLUGIN gplugin;
std::atomic<bool> shutdown_binlog_thread(false);
MYSQL* binlog_mysql_conn = nullptr;

void myvector_binlog_loop(int id);

static std::thread* binlog_thread = nullptr;

/* See myvector.h. The services are taken from the registry for each call, not
 * kept from plugin_init: the UDFs are created with CREATE FUNCTION ... SONAME
 * and can be called while the plugin itself is not installed. An index
 * operation is rare and long, so the lookups do not matter. */
bool myvector_caller_is_index_admin() {
    SERVICE_TYPE(registry)* reg = mysql_plugin_registry_acquire();
    if (!reg)
        return false;
    bool allowed = false;
    {
        my_service<SERVICE_TYPE(mysql_current_thread_reader)> thread_reader(
            "mysql_current_thread_reader", reg);
        my_service<SERVICE_TYPE(mysql_thd_security_context)> thd_context(
            "mysql_thd_security_context", reg);
        my_service<SERVICE_TYPE(global_grants_check)> grants("global_grants_check", reg);
        my_service<SERVICE_TYPE(mysql_security_context_options)> options(
            "mysql_security_context_options", reg);
        MYSQL_THD thd = nullptr;
        Security_context_handle ctx = nullptr;
        if (thread_reader.is_valid() && thd_context.is_valid() && !thread_reader->get(&thd) &&
            thd && !thd_context->get(thd, &ctx) && ctx) {
            if (grants.is_valid() &&
                grants->has_global_grant(ctx, MYVECTOR_ADMIN_PRIVILEGE,
                                         strlen(MYVECTOR_ADMIN_PRIVILEGE))) {
                allowed = true;
            } else {
                /* SUPER, as for the server's own administrative functions: an
                 * account granted ALL before MYVECTOR_ADMIN existed does not
                 * hold the new privilege, and the definer of the procedures
                 * is usually such an account. */
                bool is_super = false;
                allowed = options.is_valid() &&
                          !options->get(ctx, "privilege_super", &is_super) && is_super;
            }
        }
    } /* the services are released before the registry */
    mysql_plugin_registry_release(reg);
    return allowed;
}

/* So that MYVECTOR_ADMIN can be granted. Registering it again is not an error.
 * A failure only means it cannot be granted: SUPER still passes. */
static void myvector_admin_privilege(bool add) {
    if (!h_registry)
        return;
    my_service<SERVICE_TYPE(dynamic_privilege_register)> reg("dynamic_privilege_register",
                                                             h_registry);
    if (!add) {
        if (reg.is_valid())
            reg->unregister_privilege(MYVECTOR_ADMIN_PRIVILEGE,
                                      strlen(MYVECTOR_ADMIN_PRIVILEGE));
        return;
    }
    if (!reg.is_valid() ||
        reg->register_privilege(MYVECTOR_ADMIN_PRIVILEGE, strlen(MYVECTOR_ADMIN_PRIVILEGE)))
        MYVEC_LOG_WARN("The " MYVECTOR_ADMIN_PRIVILEGE
                       " privilege could not be registered and cannot be granted."
                       " Index administration needs SUPER.");
}

static int plugin_deinit(MYSQL_PLUGIN plugin_info) {
    (void)plugin_info;
    shutdown_binlog_thread.store(true);
    if (binlog_thread) {
        binlog_thread->join();
        delete binlog_thread;
        binlog_thread = nullptr;
    }

    /* Grants of MYVECTOR_ADMIN stay in mysql.global_grants and apply again
     * when the plugin is installed again. */
    myvector_admin_privilege(false);
    delete h_udf_metadata_service;
    if (h_registry)
        mysql_plugin_registry_release(h_registry);

    return 0; /* success */
}

static int plugin_init(MYSQL_PLUGIN plugin_info) {
    gplugin = plugin_info;
    shutdown_binlog_thread.store(false);

    h_registry = mysql_plugin_registry_acquire();
    h_udf_metadata_service = new my_service<SERVICE_TYPE(mysql_udf_metadata)>(
        "mysql_udf_metadata", h_registry);
    myvector_admin_privilege(true);

    binlog_thread = new std::thread(myvector_binlog_loop, 5);
    return 0; /* success */
}

/* Config variables of the MyVector plugin */
long myvector_feature_level;
long myvector_index_bg_threads;
char* myvector_index_dir;
char* myvector_config_file;
extern ulong myvector_max_vector_dim;

static MYSQL_SYSVAR_LONG(feature_level,
                         myvector_feature_level,
                         PLUGIN_VAR_RQCMDARG,
                         "MyVector Feature Level.",
                         nullptr,
                         nullptr,
                         2L,
                         1L,
                         100L,
                         0);

static MYSQL_SYSVAR_LONG(index_bg_threads,
                         myvector_index_bg_threads,
                         PLUGIN_VAR_RQCMDARG,
                         "MyVector Index Background Threads.",
                         nullptr,
                         nullptr,
                         2L,
                         1L,
                         100L,
                         0);

static MYSQL_SYSVAR_STR(index_dir,
                        myvector_index_dir,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_MEMALLOC,
                        "MyVector index files directory.",
                        nullptr,
                        nullptr,
                        "/mysqldata");

static MYSQL_SYSVAR_STR(config_file,
                        myvector_config_file,
                        PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_MEMALLOC,
                        "MyVector config file.",
                        nullptr,
                        nullptr,
                        "myvector.cnf");

static MYSQL_SYSVAR_ULONG(max_vector_dim,
    myvector_max_vector_dim,
    PLUGIN_VAR_READONLY | PLUGIN_VAR_RQCMDARG,
    "Maximum vector dimension allowed for index creation (default 4096, max 16383). "
    "Read-only at runtime -- set at server start.",
    nullptr,
    nullptr,
    4096,
    2,
    16383,
    0
);

static SYS_VAR* myvector_system_variables[] = {MYSQL_SYSVAR(feature_level),
                                               MYSQL_SYSVAR(index_bg_threads),
                                               MYSQL_SYSVAR(index_dir),
                                               MYSQL_SYSVAR(config_file),
                                               MYSQL_SYSVAR(max_vector_dim),
                                               nullptr};

static int myvector_sql_preparse(MYSQL_THD,
                                 mysql_event_class_t event_class,
                                 const void* event) {
    const struct mysql_event_parse* event_parse =
        static_cast<const struct mysql_event_parse*>(event);
    if (event_class != MYSQL_AUDIT_PARSE_CLASS ||
        event_parse->event_subclass != MYSQL_AUDIT_PARSE_PREPARSE)
        return 0;

    std::string rewritten_query;
    bool rewritten;
    try {
        rewritten = myvector_query_rewrite(std::string(event_parse->query.str),
                                           &rewritten_query);
    } catch (const std::exception& e) {
        my_plugin_log_message(&gplugin,
                              MY_ERROR_LEVEL,
                              "myvector_query_rewrite threw an exception (%s); "
                              "leaving the query unrewritten.",
                              e.what());
        return 0;
    }
    if (rewritten) {
        char* rewritten_query_buf = static_cast<char*>(my_malloc(
            PSI_NOT_INSTRUMENTED, rewritten_query.length() + 1, MYF(MY_WME)));
        strcpy(rewritten_query_buf, rewritten_query.c_str());
        event_parse->rewritten_query->str = rewritten_query_buf;
        event_parse->rewritten_query->length = rewritten_query.length();
        *(reinterpret_cast<int*>(event_parse->flags)) |=
            MYSQL_AUDIT_PARSE_REWRITE_PLUGIN_QUERY_REWRITTEN;
    }

    return 0;
}

/* MyVector plugin descriptor. */
static struct st_mysql_audit myvector_descriptor = {
    MYSQL_AUDIT_INTERFACE_VERSION, /* interface version */
    nullptr,                       /* release_thd()     */
    myvector_sql_preparse,         /* event_notify()    */
    {
        0,
        0,
        (unsigned long)MYSQL_AUDIT_PARSE_ALL,
    } /* class mask        */
};

/* Plugin descriptor */
mysql_declare_plugin(myvector){
    MYSQL_AUDIT_PLUGIN,                         /* plugin type             */
    &myvector_descriptor,                       /* type specific descriptor*/
    "myvector",                                 /* plugin name             */
    "myvector/p3io",                            /* author                  */
    "Vector Storage & Search Plugin for MySQL", /* description*/
    PLUGIN_LICENSE_GPL,                         /* license                 */
    plugin_init,                                /* plugin initializer      */
    nullptr,                                    /* plugin check uninstall  */
    plugin_deinit,                              /* plugin deinitializer    */
    (MYVECTOR_VERSION_MAJOR << 8) | MYVECTOR_VERSION_MINOR, /* version: major.minor */
    nullptr,                                    /* status variables        */
    myvector_system_variables,                  /* system variables        */
    nullptr,                                    /* reserved                */
    0                                           /* flags                   */
} mysql_declare_plugin_end;

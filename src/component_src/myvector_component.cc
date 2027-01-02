#include <mysql/components/component_implementation.h>
#include <mysql/components/services/udf_metadata.h>
#include <mysql/components/services/udf_registration.h>
#include <mysql/components/services/dynamic_privilege.h>
#include <mysql/components/services/mysql_current_thread_reader.h>
#include <mysql/components/services/security_context.h>
#include <mysql/components/services/mysql_runtime_error.h>
#include <cstring>
#include "myvector.h"
#include "myvector_binlog_service.h"
#include "myvector_index_store.h"
#include "myvector_innodb_store.h"
#include "myvector_log.h"
#include "myvector_udf_service.h"
#include "myvector_version.h"
#include <mysql/components/services/mysql_command_services.h>
#ifdef MYVECTOR_HAS_EVENT_TRACKING_PARSE_SERVICE
#include <mysql/components/util/event_tracking/event_tracking_parse_consumer_helper.h>
#endif

/* Required services: populated by framework when component loads */
REQUIRES_SERVICE_PLACEHOLDER(udf_registration);
REQUIRES_SERVICE_PLACEHOLDER(mysql_udf_metadata);
REQUIRES_SERVICE_PLACEHOLDER(mysql_current_thread_reader);
REQUIRES_SERVICE_PLACEHOLDER(mysql_thd_security_context);
REQUIRES_SERVICE_PLACEHOLDER(global_grants_check);
REQUIRES_SERVICE_PLACEHOLDER(dynamic_privilege_register);
REQUIRES_SERVICE_PLACEHOLDER(mysql_security_context_options);
REQUIRES_SERVICE_PLACEHOLDER(mysql_runtime_error);
/* Defined in myvector_innodb_store.cc, which uses them. */
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_command_factory);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_command_options);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_command_query);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_command_query_result);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_command_field_info);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_command_error_info);
extern REQUIRES_SERVICE_PLACEHOLDER(mysql_command_thread);

SERVICE_TYPE(mysql_udf_metadata)* myvector_component_udf_metadata = nullptr;

/* True if the user of the calling session has the global privilege priv
   (e.g. "CONNECTION_ADMIN"). False if it cannot be determined. */
bool myvector_current_user_has_global_grant(const char* priv) {
  MYSQL_THD thd = nullptr;
  Security_context_handle ctx = nullptr;
  if (!mysql_service_mysql_current_thread_reader ||
      !mysql_service_mysql_thd_security_context ||
      !mysql_service_global_grants_check)
    return false;
  if (mysql_service_mysql_current_thread_reader->get(&thd) || !thd) return false;
  if (mysql_service_mysql_thd_security_context->get(thd, &ctx) || !ctx)
    return false;
  return mysql_service_global_grants_check->has_global_grant(ctx, priv,
                                                             strlen(priv));
}

/* See myvector.h. */
bool myvector_caller_is_index_admin() {
  MYSQL_THD thd = nullptr;
  Security_context_handle ctx = nullptr;
  if (!mysql_service_mysql_current_thread_reader ||
      !mysql_service_mysql_thd_security_context)
    return false;
  if (mysql_service_mysql_current_thread_reader->get(&thd) || !thd) return false;
  if (mysql_service_mysql_thd_security_context->get(thd, &ctx) || !ctx)
    return false;
  if (mysql_service_global_grants_check &&
      mysql_service_global_grants_check->has_global_grant(
          ctx, MYVECTOR_ADMIN_PRIVILEGE, strlen(MYVECTOR_ADMIN_PRIVILEGE)))
    return true;
  /* SUPER, as for the server's own administrative functions: an account
     granted ALL before MYVECTOR_ADMIN existed does not hold the new
     privilege, and the definer of the procedures is usually such an account. */
  bool is_super = false;
  return mysql_service_mysql_security_context_options &&
         !mysql_service_mysql_security_context_options->get(
             ctx, "privilege_super", &is_super) &&
         is_super;
}

static int myvector_component_init() {
  int ret = 0;
  bool udfs_registered = false;

  if (!mysql_service_udf_registration || !mysql_service_mysql_udf_metadata) {
    return 1;
  }

  myvector_component_udf_metadata = mysql_service_mysql_udf_metadata;

  /* So that MYVECTOR_ADMIN can be granted. Registering it again is not an
     error. A failure only means it cannot be granted: SUPER still passes. */
  if (!mysql_service_dynamic_privilege_register ||
      mysql_service_dynamic_privilege_register->register_privilege(
          MYVECTOR_ADMIN_PRIVILEGE, strlen(MYVECTOR_ADMIN_PRIVILEGE)))
    MYVEC_LOG_WARN("The " MYVECTOR_ADMIN_PRIVILEGE
                   " privilege could not be registered and cannot be granted."
                   " Index administration needs SUPER.");

  ret = myvector_component::s_udf_service.register_udfs(
      mysql_service_udf_registration);
  if (ret == 0) {
    udfs_registered = true;
  } else {
    myvector_component::s_udf_service.deregister_udfs(
        mysql_service_udf_registration);
    myvector_component_udf_metadata = nullptr;
  }

  bool store_started = false;
  if (ret == 0) {  // storage=innodb indexes (RFC-005)
    store_started = myvector_store::start();
    if (store_started)
      myvector_set_index_store(myvector_store::index_store());
    else
      ret = 1;
  }

  if (ret == 0)
    ret = myvector_component::get_binlog_service().start_binlog_monitoring();

  /* A failed init leaves nothing behind: no UDFs, no storage thread. */
  if (ret != 0) {
    if (store_started) {
      myvector_set_index_store(nullptr);
      myvector_store::stop();
    }
    if (udfs_registered) {
      myvector_component::s_udf_service.deregister_udfs(
          mysql_service_udf_registration);
      myvector_component_udf_metadata = nullptr;
    }
  }

  return ret;
}

static int myvector_component_deinit() {
  // Unregister the UDFs first: MySQL refuses to unregister a UDF that a running
  // statement is using. A failed deinit leaves the component loaded, so it must
  // stay fully functional: with rollback_on_failure the UDFs already removed are
  // registered again, and we return before touching the binlog thread.
  if (mysql_service_udf_registration) {
    if (myvector_component::s_udf_service.deregister_udfs(
            mysql_service_udf_registration, true) != 0) {
      return 1;
    }
  }

  int ret = myvector_component::get_binlog_service().stop_binlog_monitoring();
  if (ret != 0 && mysql_service_udf_registration) {
    // The UDFs are already gone; put them back so the loaded component keeps working.
    myvector_component::s_udf_service.register_udfs(mysql_service_udf_registration);
    return ret;
  }

  /* The listener is stopped: no new checkpoint starts. One that is still
   * being written uses the store, so wait for it before the store goes. */
  myvector_finish_checkpoints();
  myvector_set_index_store(nullptr);
  myvector_store::stop();
  myvector_component_udf_metadata = nullptr;
  /* Grants of MYVECTOR_ADMIN stay in mysql.global_grants and apply again when
     the component is installed again. */
  if (mysql_service_dynamic_privilege_register)
    mysql_service_dynamic_privilege_register->unregister_privilege(
        MYVECTOR_ADMIN_PRIVILEGE, strlen(MYVECTOR_ADMIN_PRIVILEGE));
  return ret;
}

/* Defines the service-implementation struct (a plain global, named by
 * SERVICE_IMPLEMENTATION(component, service)) that
 * PROVIDES_SERVICE_EVENT_TRACKING_PARSE below takes the address of -- must
 * be in the same translation unit as that reference. The actual rewrite
 * logic (Event_tracking_parse_implementation::callback/filtered_sub_events)
 * lives in myvector_query_rewrite_service.cc; this just wires it up as the
 * component's provided service. */
#ifdef MYVECTOR_HAS_EVENT_TRACKING_PARSE_SERVICE
IMPLEMENTS_SERVICE_EVENT_TRACKING_PARSE(myvector_event_tracking_parse);
#endif

/* Component provides the Event Tracking Parse service (pre-parse query
 * rewrite: inline MYVECTOR(...) DDL, MYVECTOR_IS_ANN) when the running
 * MySQL version has it -- see myvector_query_rewrite_service.cc and
 * myvector#144. UDF registration is internal, not a provided service. */
BEGIN_COMPONENT_PROVIDES(myvector)
#ifdef MYVECTOR_HAS_EVENT_TRACKING_PARSE_SERVICE
PROVIDES_SERVICE_EVENT_TRACKING_PARSE(myvector_event_tracking_parse),
#endif
END_COMPONENT_PROVIDES();

/* Dependencies */
BEGIN_COMPONENT_REQUIRES(myvector)
REQUIRES_SERVICE(udf_registration),
REQUIRES_SERVICE(mysql_udf_metadata),
REQUIRES_SERVICE(mysql_current_thread_reader),
REQUIRES_SERVICE(mysql_thd_security_context),
REQUIRES_SERVICE(global_grants_check),
REQUIRES_SERVICE(dynamic_privilege_register),
REQUIRES_SERVICE(mysql_security_context_options),
REQUIRES_SERVICE(mysql_runtime_error),
REQUIRES_SERVICE(mysql_command_factory),
REQUIRES_SERVICE(mysql_command_options),
REQUIRES_SERVICE(mysql_command_query),
REQUIRES_SERVICE(mysql_command_query_result),
REQUIRES_SERVICE(mysql_command_field_info),
REQUIRES_SERVICE(mysql_command_error_info),
REQUIRES_SERVICE(mysql_command_thread),
END_COMPONENT_REQUIRES();

/* Metadata */
BEGIN_COMPONENT_METADATA(myvector)
METADATA("mysql.author", "p3io"),
METADATA("mysql.license", "GPL"),
METADATA("mysql.component.version", MYVECTOR_VERSION),
END_COMPONENT_METADATA();

/* Component declaration */
DECLARE_COMPONENT(myvector, "file://myvector")
myvector_component_init, myvector_component_deinit END_DECLARE_COMPONENT();

/* Library entry point */
DECLARE_LIBRARY_COMPONENTS &COMPONENT_REF(myvector)
END_DECLARE_LIBRARY_COMPONENTS

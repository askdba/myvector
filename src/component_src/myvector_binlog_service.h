#ifndef MYVECTOR_BINLOG_SERVICE_H
#define MYVECTOR_BINLOG_SERVICE_H

#include "mysql_component_service_base.h"
#include <string>
#include <mysql/components/my_service.h>
#include <mysql/components/component_implementation.h>

namespace myvector_component {

class MyVectorBinlogService : public mysql::mysql_service_base {
public:
    // Service interface methods
    const char* get_name() const override { return "MyVector Binlog Service"; }
    const char* get_description() const override { return "Monitors MySQL binlog for MyVector updates."; }
    uint32_t get_version() const override { return 1; }

    // Custom methods for starting and stopping the binlog thread
    virtual int start_binlog_monitoring() = 0;
    virtual int stop_binlog_monitoring() = 0;
    // Stops the binlog thread and returns the server connection ids of the binlog
    // connections it opened, comma-separated ("" if it was not running). Their server
    // sessions end shortly after; UNINSTALL COMPONENT fails until they have (#189).
    virtual std::string stop_and_list_connections() = 0;
    // Stops the binlog thread and the follower thread and starts them again, as
    // a component start does: the online indexes are loaded anew and the binlog
    // stream's start is chosen from what they hold (MYVECTOR_INDEX_TAKEOVER,
    // RFC-005 4.10). A saved stream position that belongs to another server
    // (this one is a copy of it) is dropped, and *copied says so. Returns
    // whether the listener is streaming afterwards.
    virtual bool restart_binlog_monitoring(bool* copied) = 0;

protected:
    // Destructor is protected to ensure proper memory management through factory methods
    ~MyVectorBinlogService() noexcept override = default;
};

SERVICE_INTERFACE_VERSION(MyVectorBinlogService, 1);

/** Accessor for the singleton implementation (Meyers' Singleton; defined in myvector_binlog_service.cc). */
MyVectorBinlogService& get_binlog_service();

} // namespace myvector_component

#endif // MYVECTOR_BINLOG_SERVICE_H

// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated from hid-device-26C5035r.json; opaque IOHIDDevice ABI for macOS 27.3.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
typedef enum IOHIDReportType : UInt32 {
 kIOHIDReportTypeInput = 0,
 kIOHIDReportTypeOutput,
 kIOHIDReportTypeFeature,
 kIOHIDReportTypeCount
} IOHIDReportType;
struct IOHIDCompletion;
class IOHIDElementPrivate;
class IOHIDEventQueue;
#define HID_HANDLE_REPORT handleReport
class IOHIDDevice : public IOService {
 OSDeclareAbstractStructors(IOHIDDevice)
 unsigned char originalPrivate[0xd0-sizeof(IOService)];
public:
 using IOService::setProperty;
 IOReturn Dispatch(IORPC) override;
 void free() override;
 bool init(OSDictionary *properties = nullptr) override;
 bool setProperty(const OSSymbol *aKey, OSObject *anObject) override;
 bool willTerminate(IOService *provider, IOOptionBits options) override;
 bool didTerminate(IOService *provider, IOOptionBits options, bool *defer) override;
 IOReturn configureReport(IOReportChannelList *, IOReportConfigureAction, void *, void *) override;
 IOReturn updateReport(IOReportChannelList *, IOReportUpdateAction, void *, void *) override;
 bool start(IOService *provider) override;
 void stop(IOService *provider) override;
 bool handleOpen(IOService *forClient, IOOptionBits options, void *arg) override;
 void handleClose(IOService *forClient, IOOptionBits options) override;
 bool handleIsOpen(const IOService *forClient) const override;
 bool matchPropertyTable(OSDictionary *table, SInt32 *score) override;
 IOReturn message(UInt32 type, IOService *provider, void *argument = 0) override;
 IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;
 virtual bool handleStart(IOService *provider);
 virtual void handleStop(IOService *provider);
 virtual IOReturn publishProperties(IOService *provider);
 virtual OSString *newTransportString() const;
 virtual OSString *newManufacturerString() const;
 virtual OSString *newProductString() const;
 virtual OSNumber *newVendorIDNumber() const;
 virtual OSNumber *newProductIDNumber() const;
 virtual OSNumber *newVersionNumber() const;
 virtual OSNumber *newSerialNumber() const;
 virtual OSNumber *newPrimaryUsageNumber() const;
 virtual OSNumber *newPrimaryUsagePageNumber() const;
 virtual IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const = 0;
 virtual IOReturn handleReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options = 0);
 virtual IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options);
 virtual IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options);
 virtual IOMemoryDescriptor *getMemoryWithCurrentElementValues() const;
 virtual IOReturn registerElement(IOHIDElementPrivate *element, UInt32 *cookie);
 virtual IOReturn startEventDelivery(IOHIDEventQueue *queue, UInt32 type, UInt32 size);
 virtual IOReturn stopEventDelivery(IOHIDEventQueue *queue, UInt32 type);
 virtual IOReturn checkEventDelivery(IOHIDEventQueue *queue, UInt32 type, bool *started);
 virtual IOReturn updateElementValues(UInt32 *cookies, UInt32 cookieCount = 1);
 virtual IOReturn postElementValues(UInt32 *cookies, UInt32 cookieCount = 1);
 virtual OSString *newSerialNumberString() const;
 virtual OSNumber *newLocationIDNumber() const;
 virtual IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options, UInt32 completionTimeout, IOHIDCompletion *completion);
 virtual IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options, UInt32 completionTimeout, IOHIDCompletion *completion);
 virtual OSNumber *newVendorIDSourceNumber() const;
 virtual OSNumber *newCountryCodeNumber() const;
 virtual IOReturn handleReportWithTime(AbsoluteTime timeStamp, IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options = 0);
 virtual OSNumber *newReportIntervalNumber() const;
 virtual IOReturn handleReportWithTimeAsync(AbsoluteTime timeStamp, IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options = 0, UInt32 completionTimeout = 0, IOHIDCompletion *completion = 0);
 virtual OSArray *newDeviceUsagePairs();
 virtual IOReturn createInterface(UInt32 index);
 virtual IOReturn destroyInterface(UInt32 index);
 virtual bool conformsTo(UInt32 usagePage, UInt32 usage);
 virtual void completeReport(OSAction *action, IOReturn status, UInt32 actualByteCount);
 virtual IOReturn updateElementValues(UInt32 *cookies, UInt32 cookieCount, UInt32, UInt32, IOHIDCompletion *, IOBufferMemoryDescriptor *);
 virtual IOReturn postElementValues(UInt32 *cookies, UInt32 cookieCount, UInt32, UInt32, IOHIDCompletion *);
 virtual void _RESERVEDIOHIDDevice18();
 virtual void _RESERVEDIOHIDDevice19();
 virtual void _RESERVEDIOHIDDevice20();
 virtual void _RESERVEDIOHIDDevice21();
 virtual void _RESERVEDIOHIDDevice22();
 virtual void _RESERVEDIOHIDDevice23();
 virtual void _RESERVEDIOHIDDevice24();
 virtual void _RESERVEDIOHIDDevice25();
 virtual void _RESERVEDIOHIDDevice26();
 virtual void _RESERVEDIOHIDDevice27();
 virtual void _RESERVEDIOHIDDevice28();
 virtual void _RESERVEDIOHIDDevice29();
 virtual void _RESERVEDIOHIDDevice30();
 virtual void _RESERVEDIOHIDDevice31();
 virtual void _RESERVEDIOHIDDevice32();
 virtual void _RESERVEDIOHIDDevice33();
 virtual void _RESERVEDIOHIDDevice34();
 virtual void _RESERVEDIOHIDDevice35();
 virtual void _RESERVEDIOHIDDevice36();
 virtual void _RESERVEDIOHIDDevice37();
 virtual void _RESERVEDIOHIDDevice38();
 virtual void _RESERVEDIOHIDDevice39();
 virtual void _RESERVEDIOHIDDevice40();
};
static_assert(sizeof(IOHIDDevice)==0xd0,
"Original IOHIDDevice instance size");

#pragma once

#include "object.h"
#include "console.h"
#include "psci.h"
#include "usb_transport.h"

// Initialize once, before publishing the DeviceCatalog. Only the worker calls
// the transport. stop hooks take no references and never wait for hardware.
void usb_service_init(UsbTransport* transport);
uint64_t usb_service_open(const NevaMessage* message);
void usb_service_domain_stopped(NevaObject* domain);
void usb_service_pump(void);
void usb_service_start_worker(IConsole* console, PsciConduit conduit);
int usb_service_idle(void);

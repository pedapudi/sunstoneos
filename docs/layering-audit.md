# SunstoneOS layering and remaining integration work

SunstoneOS links the board support, FreeRTOS and device services into one
image. The build adds zero or one trusted application, with optional
application tasks. [The image guide](os-image.md) covers the base image and
application selection. [The application interface](designs/app-abi.md)
defines the calls and linked declarations.

## Layer responsibilities

| Layer | Owns |
| --- | --- |
| Board and SoC support | Register programming, boot and EL3 monitor, physical interrupt routing, power and clock mechanisms |
| OS kernel and services | Scheduling, resource ownership, device queues, memory, storage, shell and supervision |
| Image and launch | Link composition, launch contract, host channel and generic result decoding |
| Application | Models, program code, task placement, input formats, policies and result decoding |

The [core build](../cmake/sunstone-os-core.cmake) needs no application
checkout. [CMake](../cmake/external-applications.cmake) registers explicit
checkouts and resolves a default path only for the selected application.
For example, the [Mimus checkout](../apps/mimus/source.json) supplies its
recognizer and GPU kernel. The [image selector](../cmake/a733-os.cmake)
groups single-source applications and specifies hardware test exceptions.
The [image build](../cmake/sunstone-image.cmake) links each common service once.

The [device model](os-device-services.md#device-model) separates service
activation, hardware ownership and attachment identity. [Image settings](os-image.md#choosing-device-support)
select drivers. SSH and the video codecs link separately.

The boot contract identifies the boot source and bench volume geometry.
[Startup tables](../apps/os/image-tables.c) define service startup and
interrupt routing. The [NPU placement check](../checks/latency-npu.py)
compares the interrupt route with the owner task in the linked image.

[Application startup](../apps/os/application.c) waits for the storage
worker to publish the mount result, including failure. The application
declares its placement and supervision window. [USB0](../apps/os/usb0.c)
dispatches OS and application requests. The [host](../include/sunstone_host.h)
can read the generic result once the application finishes. Reading physical
memory requires a quiescent halt.

GPU compute takes a trusted program, memory leases and generic job
descriptors. The NPU service owns model resources, execution and retirement.
I2S delivers samples in an application-selected supported format, with
headroom for the application's container header. Bluetooth headset PCM is a
separate Classic event source. [GPU queue](designs/gpu-compute-queue.md),
[NPU interface](../include/sunstone_npu_service.h) and [capture interface](../include/sunstone_app.h)

[Storage](../apps/os/storage.c) owns the request queue, the FAT32 mount
and the [volume access rules](../apps/os/volume.c). SSH translates SFTP
operations to [file requests](../include/sunstone_file_request.h) and
releases card login keys after each check. Storage, SSH and the console
use [zeroed owner memory](../apps/os/owner-memory.h) and wipe private
buffers before release.

[Board tasks](../apps/os/main.c) have named [slots](../apps/os/board-slots.h)
for creation, notification and shutdown. The [supervisor](../apps/os/os-services.h)
uses distinct IDs. Keep the two sets separate when adding a task.

## Remaining integration work

### Management alongside a workload

Every image offers [USB diagnostics](designs/system-information.md#diagnostics-over-usb).
[Management options](os-image.md#usb-console-and-ssh) add cable provisioning
or SSH alongside the application. Applications that register their own
commands control SSH startup.

Verify setup, diagnostics and file upload during a workload. Test cable
recovery, halt and reboot without Wi-Fi. To verify [network recovery](status/ssh.md),
check `wifi status` and `net` over USB at link loss and return. Run a fresh
SSH command at the reacquired address. The listener can outlive the lease.

### Independent USB serial devices

The [native driver](../drivers/usb/host/serial-native.c) and
[OS service](../apps/os/usb-service.c) keep one receive loan, one write
and one configuration or control request per port. Attachment IDs select
devices. Sequence numbers identify results.
The USB owner still serializes transfers on the shared control endpoint.
A worker can [wait for USB activity](application-guide.md) between attempts.

The [ESP client](../apps/esp-flash/espflash_port.c) identifies a port but
uses single-device write and control calls. Bind both to that attachment
and check the source of received data. Test replacement between selection
and submission in the host model. Recheck identity after enumeration
before issuing further commands.

Verify simultaneous traffic through a physical hub. Hold one receive
buffer, stall a write and reset that device while checking the other
devices for lost or misdirected data. [Host coverage](status/usb.md)

### Media buffers

The [JPEG decoder](../apps/os/video_decode.c) keeps its input stable after
header validation and packs the active rows into application memory.
Packing took 0.866 ms of a 13.648 ms [1080p decode](status/display-g2d.md#g2d).
Keep one packed layout unless a live workload needs the padded planes.
Direct output would require aligned storage, explicit plane offsets and
a memory hold through device stop and unmapping.

## Completion test

Use a small external workload that adds no OS source changes. Build through
its own registration and launch it with the standard runner. Verify that a
workload combining camera input and inference can use the same diagnostic
commands and file transfer workflow as a shell image. Exercise an absent
optional device, confirm that application startup reports the available
volume or its failure, and check that a stop retires device work before
return. Keep recognition and accelerator qualification tied to their
own artifacts. [Bench launch](board-runner.md#launch-an-os-image-on-the-bench),
[SSH status](status/ssh.md) and [hardware inventory](hardware.md)

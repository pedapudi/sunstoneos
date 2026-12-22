# SunstoneOS layering and remaining integration work

SunstoneOS links the board support, FreeRTOS and device services into one
image. The build adds zero or one trusted application, with optional
application tasks. [The image guide](os-image.md) covers the base image and
application selection. [The application interface](designs/app-abi.md)
defines the calls and linked declarations.

## Current merged boundary

| Layer | Owns |
| --- | --- |
| Board and SoC support | Register programming, boot and EL3 monitor, physical interrupt routing, power and clock mechanisms |
| OS kernel and services | Scheduling, resource ownership, device queues, memory, storage, shell and supervision |
| Image and launch | Link composition, launch contract, host channel and generic result decoding |
| Application | Models, program code, task placement, input formats, policies and result decoding |

The base image builds from `sunstone-a733-os-core` without an application
checkout. [CMake](../cmake/external-applications.cmake) registers explicit
checkouts and resolves a default path only for the selected application.
Mimus supplies its recognizer and GPU kernel from its own repository.
[Image selection](../cmake/a733-os.cmake) and [the source record](../apps/mimus/source.json)

The boot contract supplies the source and the bench volume geometry. The
storage worker publishes the mount result before application main. The
application declares its placement and supervision window and calls the
linked services it uses. USB0 dispatches OS and application operations and
reads the generic result after halt. [Startup tables](../apps/os/image-tables.c),
[application lifecycle](../apps/os/application.c) and
[host interface](../include/sunstone_host.h)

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

The [image selector](../cmake/a733-os.cmake) groups single-source
applications and specifies hardware test exceptions. External applications
can register independently. The [image build](../cmake/sunstone-image.cmake)
links each common service once, even if a registration names it explicitly.

## Remaining integration work

### Management alongside a workload

The OS can add cable setup or a card-backed SSH listener to a workload
through [image configuration](designs/ssh.md#2-layers-and-placement).
Applications that register their own commands retain control of SSH
startup. The [USB console](../apps/os/ssh-info.c) offers setup when the
image links the local handler.

Verify setup, diagnostics and file upload while a board runs a
workload. Test cable recovery, halt and reboot with Wi-Fi unavailable.

### Independent USB serial devices

The [native driver](../drivers/usb/host/serial-native.c) polls multiple
ports but lends one receive buffer at a time. The [OS service](../apps/os/usb-service.c)
also shares one write and one configuration request across devices. A
held sensor buffer can delay another sensor, and a stalled output can
block commands to a different device. [USB waits](../include/sunstone_app.h)
currently serve the main task.

Give each open port its own receive loan, write, configuration and waiting
task. Keep the attachment ID on every request so a replacement device
cannot inherit it. Register the waiter before checking readiness, as in
[application waits](../apps/os/application.c). Extend the [USB service
check](../checks/app-usb-service.c) to hold a receive buffer and block a
write on one device while a second device makes progress. Disconnect
the first and check that the second continues.

### Service composition and media buffers

The [core build](../cmake/sunstone-os-core.cmake) groups audio, GPU, NPU and
radio sources by filename. All four groups link into every OS image. Before
combining them, check which compile options must remain local. In particular,
keep the [linked NPU interrupt route](../checks/latency-npu.py) consistent
with the task that services it. SSH and the video codecs remain optional.

The [JPEG decoder](../apps/os/video_decode.c) packs output rows into
application memory. Measure the copy separately in a full-size frame
pipeline before adding a second layout. Direct output would need verified
alignment, explicit plane offsets and a memory hold through device stop
and unmapping. Keep the input stable after header validation.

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

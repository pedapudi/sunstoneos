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

The [native driver](../drivers/usb/host/serial-native.c) and
[OS service](../apps/os/usb-service.c) keep one receive loan, one write
and one configuration or control request per port. The application uses
attachment IDs to address devices and sequence numbers to collect results.
The USB owner still serializes transfers on the shared control endpoint.
A worker can [wait for USB activity](application-guide.md) between attempts.

Verify simultaneous traffic through a physical hub. Hold one receive
buffer, stall a write and reset that device while checking the other
devices for lost or misdirected data. [Host coverage](status/usb.md)

### Service composition and media buffers

The [core build](../cmake/sunstone-os-core.cmake) compiles audio, GPU, NPU
and radio with the rest of the core. The [NPU placement check](../checks/latency-npu.py)
compares the interrupt route with the owner task in the linked image.
SSH and the video codecs remain optional.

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

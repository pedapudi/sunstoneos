# SunstoneOS layering and remaining integration work

SunstoneOS links board support, FreeRTOS, and device services into one
image, then optionally adds one trusted application with its own tasks.
Keeping application logic outside the OS core ensures that any workload
(a speech recognizer, a robotics controller, or a diagnostic shell) builds
against the same general operating system interface.
[The image guide](os-image.md) covers base images and application selection,
and [the application interface](designs/app-abi.md) defines the C calls and
linked declarations.

## Layer responsibilities

| Layer | Owns |
| --- | --- |
| Board and SoC support | Register programming, boot and Exception Level 3 (EL3) monitor, physical interrupt routing, power and clock mechanisms |
| OS kernel and services | Scheduling, resource ownership, device queues, memory, storage, shell, and supervision |
| Image and launch | Link composition, launch contract, host channel, and generic result decoding |
| Application | Models, program code, task placement, input formats, policies, and result decoding |

The [core build](../cmake/sunstone-os-core.cmake) compiles without any
application checkout. [CMake](../cmake/external-applications.cmake)
registers explicit checkouts from `SUNSTONE_EXTERNAL_APPLICATIONS` and
resolves a default path only for the selected application. For example,
the [Mimus checkout](../apps/mimus/source.json) supplies its own speech
recognizer and graphics processing unit (GPU) kernel. The
[image selector](../cmake/a733-os.cmake) groups single-source in-tree
applications and lists hardware test targets, while the
[image build](../cmake/sunstone-image.cmake) links each shared OS service
once.

The [device model](os-device-services.md#device-model) separates service
activation, hardware ownership, and attachment identity.
[Image settings](os-image.md#choosing-device-support) select which driver
groups are linked or enabled at boot, while Secure Shell (SSH) and the
video codecs link separately through an application's `LIBRARIES`.

The boot contract tells the OS whether it booted from microSD or RAM and
gives the RAM bench volume bounds. [Startup tables](../apps/os/image-tables.c)
define service startup order and interrupt routing. The
[neural processing unit (NPU) placement check](../checks/latency-npu.py)
verifies that the NPU interrupt route matches its owner task core in the
linked binary.

[Application startup](../apps/os/application.c) waits for the storage
worker to publish the FAT32 mount outcome (success or failure) before
entering application main. The application declares its main-task placement
and supervision window in code. [USB0](../apps/os/usb0.c) dispatches OS
control requests and application mailbox requests independently. The
[host](../include/sunstone_host.h) can read the generic result record once
`ss_finish()` publishes it, and can read physical memory only after a
quiescent halt.

GPU compute accepts a trusted shader program, memory leases, and generic
job descriptors. The NPU service owns model allocations, inference
execution, and retirement. Inter-IC Sound (I2S) delivers pulse-code
modulation (PCM) samples in an application-chosen supported format with
64 bytes of writable headroom for an application container header.
Bluetooth headset PCM arrives separately through Classic audio events. See
the [GPU queue](designs/gpu-compute-queue.md),
[NPU interface](../include/sunstone_npu_service.h), and
[capture interface](../include/sunstone_app.h).

[Storage](../apps/os/storage.c) owns the request queue, the FAT32 mount,
and the [volume access rules](../apps/os/volume.c). SSH translates SSH File
Transfer Protocol (SFTP) requests into
[file requests](../include/sunstone_file_request.h) and releases card login
keys after each authentication check. Storage, SSH, and the USB console
allocate from [zeroed owner memory](../apps/os/owner-memory.h) and scrub
private buffers before releasing them.

[Board tasks](../apps/os/main.c) use named [slots](../apps/os/board-slots.h)
for creation, notification, and shutdown. The
[supervisor](../apps/os/os-services.h) assigns separate task IDs for
liveness checks. Keep those two ID spaces distinct when adding a task.

## Remaining integration work

### Management alongside a workload

Every image serves [USB diagnostics](designs/system-information.md#diagnostics-over-usb).
[Management options](os-image.md#usb-console-and-ssh) add USB cable
provisioning (`SUNSTONE_MANAGEMENT=usb`) or network SSH
(`SUNSTONE_MANAGEMENT=ssh`) alongside any application. Applications that
register their own SSH commands manage SSH startup directly.

Physical verification still needs to cover setup, diagnostics, and file
uploads running concurrently with an active workload, plus cable recovery,
halt, and reboot without Wi-Fi. To verify
[network recovery](status/ssh.md), watch `wifi status` and `net` over USB
across link loss and return, then execute a fresh SSH command at the
reacquired address (noting that the SSH listener can outlive an IPv4 lease).

### Independent USB serial devices

The [native driver](../drivers/usb/host/serial-native.c) and
[OS service](../apps/os/usb-service.c) track one borrowed receive buffer,
one outbound write, and one configuration or line-control request per port.
Attachment IDs select devices, and sequence numbers pair completions with
requests. The USB owner still serializes control transfers on the shared
control endpoint. Workers can [wait for USB activity](application-guide.md)
between calls.

The [ESP flash client](../apps/esp-flash/espflash_port.c) binds traffic to
its chosen attachment ID and verifies identity after re-enumeration. See
the [selection rules](usb-serial.md) for adapters without serial numbers.

Physical qualification still needs simultaneous traffic through a hardware
hub, holding one receive buffer, stalling a write, and resetting one device
while confirming that other ports neither lose nor mix data.
[Host coverage](status/usb.md)

### Media buffers

The [JPEG decoder](../apps/os/video_decode.c) keeps its input buffer stable
after header validation and packs the active decoded rows into application
memory. Packing took 0.866 ms of a 13.648 ms
[1080p decode](status/display-g2d.md#g2d). Keeping a single packed layout
avoids extra buffer-ownership complexity unless a live workload requires
padded planes directly. Direct output would require aligned allocations,
explicit plane offsets, and holding the output buffer through hardware stop
and unmapping.

## Completion test

Build a small external workload that changes no OS source files, register it
through `SUNSTONE_EXTERNAL_APPLICATIONS`, and launch it with the standard
board runner. Verify that a workload combining camera capture and inference
supports the same diagnostic commands and file-transfer workflow as
`ssh-shell`. Exercise an absent optional device, confirm that application
startup sees the mounted volume or its failure cleanly, and verify that an
OS stop retires hardware work before returning. Keep speech recognition and
accelerator qualification tied to their dedicated evidence records. See
[bench launch](board-runner.md#launch-an-os-image-on-the-bench),
[SSH status](status/ssh.md), and [hardware inventory](hardware.md).

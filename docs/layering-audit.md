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

## Remaining integration work

### Management alongside a workload

The OS can add cable setup or a card-backed SSH listener to a workload
through [image configuration](designs/ssh.md#2-layers-and-placement).
Applications that register their own commands retain control of SSH
startup. The [USB console](../apps/os/ssh-info.c) offers setup when the
image links the local handler.

Verify setup, diagnostics and file upload while a board runs a
workload. Test cable recovery, halt and reboot with Wi-Fi unavailable.

### Application-neutral startup and build inputs

The OS image selector contains individual branches for in-tree tests and
some application-name conditions in the OS core build. Ordinary applications
can register from their own checkout. Move probe-specific build choices into
their own registration where they can be expressed as target inputs, and
keep deliberate hardware test exceptions explicit.
[Application selection](../cmake/a733-os.cmake) and
[OS core composition](../cmake/sunstone-os-core.cmake)

The [image build](../cmake/sunstone-image.cmake) links SD and FAT32 once
for every application. External registrations can still list those services
explicitly. The image build discards the duplicate entries.

### Storage ownership and shell dependencies

Storage owns the FAT32 mount and file descriptors. Its request dispatch and
volume state still use types with SSH names, and the SSH file binding is built
into every image through the storage object library. Put the shared request
and file types with their storage owner and keep the SFTP adaptation in SSH.
Preserve file policy, cancellation, write fencing and the single worker.
[Storage owner](../apps/os/storage.c) and
[storage object sources](../cmake/sunstone-os-core.cmake)

### Board tasks and allocation

[Startup](../apps/os/main.c) assigns board task slots by position.
[Radio](../apps/os/radio.c) and [shutdown](../apps/os/cpu-return.c)
refer to those slots by number. Name each slot alongside its entry point,
priority and stack before changing task placement. Keep the separate
[supervision IDs](../apps/os/os-services.h). Index 5 selects the radio
task in the board table and the application in the supervision table.

The [storage](../apps/os/storage.c), [shell](../apps/os/ssh.c) and
[console](../apps/os/console.c) allocation callbacks each zero memory
that the [OS allocator](../apps/os/owner-memory.h) already clears. Share
the allocation contract before removing clears. Standalone allocators
may return uninitialized bytes. Preserve the wipes on release.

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

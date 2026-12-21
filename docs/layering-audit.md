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

The base image builds from `sunstone-a733-os-core`. CMake registers an
application checkout and composes its sources and library inputs separately.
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

The built-in USB shell and SSH share the diagnostic command engine. The
SSH object library is selected through application registration, the
application starts the listener, and Wi-Fi and Bluetooth management
commands are selected by the literal `ssh-shell` build name. The board
setup command belongs to the SSH library even though its transport is USB.
As a result, switching from the setup image to a workload changes the
available commands and can remove the only way to repair network settings
over the cable. [Console command table](../apps/os/ssh-info.c),
[SSH build rules](../cmake/sunstone-os-core.cmake) and
[shell application](../apps/ssh-shell/main.c)

Give a managed image an explicit OS-side configuration for the SSH listener
and the existing management commands. Keep application command registration
available for workload-specific operations. Link cable provisioning with
the local management commands so a lost Wi-Fi connection can be repaired
over USB. Verify the same setup, diagnostics and file upload workflow with a
workload running, including stop and reboot while the network is unavailable.

### Application-neutral startup and build inputs

`tools/configure.py` resolves the pinned mimus checkout whenever the source
record is present and `MIMUS_DIR` is omitted. OS-only builds and unrelated
applications therefore need an explicit empty override when that checkout
is absent. Resolve the compatibility checkout only when mimus is selected
or the caller explicitly requests it. [Configure tool](../tools/configure.py)

The OS image selector contains individual branches for in-tree tests and
some application-name conditions in the OS core build. Ordinary applications
can register from their own checkout. Move probe-specific build choices into
their own registration where they can be expressed as target inputs, and
keep deliberate hardware test exceptions explicit.
[Application selection](../cmake/a733-os.cmake) and
[OS core composition](../cmake/sunstone-os-core.cmake)

The image already links SD and FAT32 for every application. Several
registrations still list them explicitly, and the image function removes
those entries before linking. Migrate any remaining callers that follow the
older convention before removing that compatibility handling.
[Image link function](../cmake/sunstone-image.cmake)

### Storage ownership and shell dependencies

Storage owns the FAT32 mount and file descriptors. Its request dispatch and
volume state still use types with SSH names, and the SSH file binding is built
into every image through the storage object library. Put the shared request
and file types with their storage owner and keep the SFTP adaptation in SSH.
Preserve file policy, cancellation, write fencing and the single worker.
[Storage owner](../apps/os/storage.c) and
[storage object sources](../cmake/sunstone-os-core.cmake)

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

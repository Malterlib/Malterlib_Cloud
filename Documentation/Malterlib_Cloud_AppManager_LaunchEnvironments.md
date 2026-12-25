# AppManager Launch Environments

Use `--environment-add` to create an environment and `--launch-environment` to assign an application to it.
Applications without a launch environment run directly on the host.

| Type | Where applications run | Application files |
| --- | --- | --- |
| Local | On the host through an agent running with AppManager's privileges | Host application directory |
| Container | In a Linux container shared by applications assigned to the environment | Persistent storage mounted in the container |
| VM | In a macOS guest on an Apple silicon host | Data disk mounted by the guest |

Local environments are only meant for tests. They don't isolate applications from the host, and applications can keep
running and be launched a second time if the agent crashes. Run applications without a launch environment instead.

## Containers

`--environment-add` defaults to Container. Linux uses Docker. On macOS, `--container-runtime` selects
`AppleContainer` or `Colima`. AppleContainer is the default and requires Apple silicon and macOS 26 or later.
Colima runs Docker in a shared VM.

A stopped container can be reused while its creation settings match. To apply a creation setting to a running
container, use `--environment-restart`. Recreation discards the writable layer, including packages installed there,
and keeps persistent application data.

`--environment-pull` pulls the configured image before requesting replacement. Acquiring Colima can first restart the
shared VM and independently replace containers whose settings changed. If the environment stays stopped after the
command returns, the next creation attempts another pull. An unsuccessful pull during creation can fall back to a
cached image.

`--environment-bash` prints a runtime command. Quote arguments containing spaces or shell metacharacters before
running it.

### Shared Colima settings

`--colima-settings` shows or changes the configured CPU count, memory and disk size. The disk can grow. A later start
or pull can apply pending shares or sizing by restarting the shared VM and its environments. Removal can use the
running VM with its current configuration. Its permission check covers a snapshot of running or starting environments.
A later VM restart can affect environments outside that snapshot.

## macOS virtual machines

VM environments require Apple silicon, macOS 26 or later and AppManager built with the macOS 26 SDK or later.
Create a bundle from a restore image with `--vm-image-create` and select it with `--vm-image`. The bundle contains
a writable system disk and is reserved for one environment.

First-boot provisioning requires a macOS 27 or later host and restore image, and a build with the macOS 27 SDK
or later. Use an empty `--provision-username` to leave setup to the operator. During an AppManager-hosted start,
SSH bootstrap uses the account saved in the bundle and requires the saved `--provision-enable-ssh` flag. Enabling
Remote Login inside the guest alone does not enable bootstrap. Without bootstrap, an AppManager-hosted start
requires an agent already installed for the environment.

Run `--environment-window` in a graphical session on the host. AppManager stops any existing instance before the
client boots the bundle. This is useful for guest setup. Booting in a client window can apply provisioning without
installing an agent. Use `--vm-settings --window` to show the display of AppManager-hosted VMs in a graphical session.
Changing that preference can restart running VMs. The client retains control of a VM it opened. If its agent is
unavailable, close the window to stop it.

## Permissions and connections

The command line and remote API require permission for the operation and applicable environment. Assigning an
application to an environment requires access to both. Explicit agent and parent applications also require access
under their supplied names.

`AppManager/EnvironmentHostAccess` covers extra container mounts and runtime arguments, network selections other than
`bridge`, `default` and `none`, and setting a nonempty `--os-dependencies` list on a Local environment.
Extra mounts cannot use paths below `/opt/Malterlib/Data` and `/opt/Malterlib/Agent` in the container.
Networks can be shared. Use `none` for Docker on Linux when the container needs no network. The agent can still connect
through the host Unix socket. Colima and AppleContainer agents connect over the runtime network. A VM uses a virtio
forward for its AppManager connection.

## Agent distributions

Local environments default to the host's AppManager executable. Containers and VMs default to
`SelfUpdate.<Platform>` for their guest platform. The host-platform alias can fall back to the host's self-update
source. Use `--agent-application` to select an explicit source.

For example, use `--application-enable-self-update --agent-platforms Linux-arm64` to install a Linux agent
distribution on an arm64 macOS host. Explicit host-platform entries are skipped. A bare platform selects a
VersionManager package when no `--from-file` is set. Use `<Platform>=<Path>` for a local package. If the main
`--from-file` package is for another platform, it supplies that agent instead of the host source. With
`--from-file`, give a path for any additional guest platform.

Normal application updates refresh the host-side distributions. Updating a configured source can schedule an idle
restart. The guest deadline ends guest-only waits, but host work and in-flight file applies can still delay the
restart. A VM without SSH bootstrap can continue using its existing guest agent.

## Application storage and backups

The host unpacks packages and sends staged files to container and VM agents. The agent assigns ownership and applies
the files in guest storage. The host replaces files for Local applications. Environment application scripts run through
the agent.

Docker on Linux mounts a host directory. Daemons with `userns-remap` are not supported, and on a host with SELinux the
directories of the AppManager need labels that containers can write to. Colima mounts a separate disk image per environment inside its shared VM.
AppleContainer uses runtime-managed named volumes. VMs mount a separate application data disk. Guest-managed files
cannot move to another environment or to the host through a settings change and cannot use host backups or AppManager
application encryption. To move a Local application back to the host, use
`--application-change-settings --name <Application> --launch-environment ""`.

### Encrypted parents and mounts

`--parent-application` keeps environment storage under the application's directory. The parent cannot be removed
while an environment uses its storage. On Linux an encrypted parent must be open before the environment starts.
On macOS, parent-backed container storage requires Colima. The container's writable layer, runtime logs and extra
mounts can use other storage. `--container-read-only` leaves a writable `/tmp`.

AppManager compares configured extra mount source paths with encrypted storage paths at startup and recorded mount
paths when closing encryption. These are string comparisons without filesystem alias resolution. AppManager does not
track mounts supplied in extra runtime arguments.

Closing encryption stops affected environments. An ordinary close waits for admitted guest package maintenance within
the guest deadline and for in-flight file-apply replies. Orderly shutdown skips those waits. AppManager drains host
staging writes for environments stored under the encrypted application before unmounting. If shutdown ends that wait
while a write is in progress, encryption can remain open.

`.Environment` and `.VMImages` are reserved for environment storage and bundles. Keep those paths out of backup
remaps. A manifest scan checks exclusions against mapped paths, while live notifications check the source paths.
Remapping can expose guest-written files to host backups.

### Removal and retained data

Remove applications assigned to a container or VM before removing the environment. Local applications can also be
reassigned. Removal keeps persistent application data by default. A later environment with the same name, type,
parent and runtime can reuse it. Installing a package over retained files can require `--force-install`.

Use `--delete-application-data` to delete an application's guest files or the environment's storage. When
removing an environment, this also deletes application data left by an earlier environment with the same
name, parent and type, and the same runtime for containers.
Environment removal keeps the VM image bundle and discards a removed container's writable layer.

If an incomplete environment deletion blocks startup, retry removal with `--delete-application-data`. A failed
application deletion can leave launch blocked. Retry removal to finish or explicitly start the application to use
the files that remain. Deleting a guest application's data can temporarily boot a manually stopped environment.
To delete retained environment storage later, add the environment with the same settings and `--auto-start=false`,
then remove it through the command line with `--delete-application-data`.

## Starts, stops and shutdown

Applications can start their environment on demand. `--auto-start` also enables automatic starts, subject to storage
and mount availability. `--environment-stop` blocks automatic starts. An explicit start or restart can clear the
block even if startup then fails.

Ordinary stops and restarts wait for application work. A shared deadline limits guest-only deferrals, and each idle
wait can still time out on host work. An in-flight file apply has its own reply timeout. The guest can keep applying
files after the host stops waiting. A lost reply can leave the host recording an older version while guest files
have changed. Automatic launch remains blocked in that case. Update again to replace the files or explicitly start
the application to use what remains.

The shutdown budget of an installed AppManager is 60 seconds less than the max shutdown time after which the service
manager kills the daemon, or a third less when that time is shorter than 180 seconds. The default max shutdown time of
180 seconds gives 120 seconds. macOS kills a daemon after at most 60 seconds, which gives 40 seconds. `--daemon-update
--max-shutdown-time=<Seconds>` changes the max shutdown time of an installed AppManager while it runs. Use
`--daemon-restart` or a reboot to apply it. Windows only applies the time to global daemons, and waits that long for them
when the system shuts down. An AppManager that the service manager does not start, such as the agent in
a container, has 90 seconds. `--shutdown-timeout` sets the budget directly. Environment stops proceed alongside
application and update handling. Shutdown can interrupt scripts, package maintenance and file updates. AppManager can
directly force-stop VMs it owns. For a client-owned VM, graceful shutdown can ask its agent to power off.

## OS dependencies and patching

AppManager installs matching OS dependencies declared by an application package before launch. The agent installs
packages for environment applications. Use `--os-dependencies` for packages needed by the environment itself.
A failure to install that list blocks host-dispatched launches waiting for configuration. Prepare read-only
container images with the packages and application accounts they need.

Apt can repair interrupted dpkg work even when requested packages are already present or automatic upgrades are
disabled. An interrupted pacman run can leave a database lock that requires administrator attention. The host
maintains the OS shared by Local agents. Guest agents can receive the host's automatic update settings in writable
containers and VMs. Automatic Linux patching uses apt where supported.

When a Linux guest requires a restart and its configuration enables `AutomaticReboot`, the agent follows the
schedule in its time zone and requests an environment restart. The host checks its setting again on receipt.
A successful reply acknowledges the request checks. AppManager reads its host setting at startup.

Environment restarts can stop applications that depend on the environment's applications. Ordinary dependency
failure settings do not exempt those applications from the restart. Guest package work and reboot prevention can
defer automatic restarts within the guest limit. Manual environment restarts ignore sensor requests.

## Isolation

Treat host configuration, application packages and update scripts as trusted inputs. Treat guest reports as
guest-controlled. Local agents share the host. Extra mounts and backup remapping can expose guest-written files
to the host. Container network access depends on runtime and network configuration. Colima environments also share
the VM and its configured host shares. Use network or firewall policy where workloads require separation from
the host or routed services.

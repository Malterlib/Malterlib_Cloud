# AppManager Architecture

For command usage and runtime requirements, see [AppManager launch environments](Malterlib_Cloud_AppManager_LaunchEnvironments.md).

## State ownership

`CAppManagerActor` owns the application records and state database. Its `CActorInternal` components share the containing
actor's context, so a change can check application and environment state in the same turn. `CEnvironmentManager` owns the
environment records and lifecycle flags. Instance actors report events to the manager. A suspended check can resume after
another call has changed the state, so check synchronously when the next operation relies on the result.

The AppManager sources are under `Apps/AppManager/Source`.

| Directory | Responsibility |
| --- | --- |
| `Environment` | Host-side lifecycle, agent connections and environment settings |
| `EnvironmentAgent` | Agent-side process, storage and script operations |
| `EnvironmentTypes` | Instance actors and shared container runtimes |
| `Scripts` | Embedded scripts and runtime configuration templates |

Use `CEnvironmentSettings::f_Traits` when behavior depends on an environment property such as guest-managed storage.

## Instance and runtime lifetime

The manager creates an instance actor with the settings from that start. It checks storage, mounts and cancellation after
preparation and before calling `f_Launch`. Save the container launch ID and ticket-request token before creation so a
container that survives AppManager can reconnect using those values.

`CContainerEnvironmentActor` represents one instance. `CContainerActor` can address a container that outlives that instance.
Keep a Colima runtime use during startup, including a stop before reattaching a reused container. Release a use before
waiting for a separate start or idle check that can depend on a VM restart. The restart's stop pass runs without acquiring
a use because the restart waits for that pass.

A command-line window client owns the VM it boots. Reserve the bundle through the handoff so another start cannot use it
concurrently. Direct host-side force-stop requires an instance AppManager owns.

## Work admission and shutdown

- Acquire the `CEnvironmentLease` in the same actor turn that admits an install, file apply or script. The operation holds
  the lease for the duration of its work. A separate idle check can also see application operations and agent package work.
- Share a monotonic deadline across related guest waits. Keep admission to new file applies closed after the cutoff.
  In-flight applies can outlast the host wait. The agent serializes later staging and cleanup against an apply for the
  same application name.
- Save the data-removal flag before deleting storage so a partly deleted environment cannot start.
- Launch long commands through `CShutdownController::f_Launcher`. Ending a wait can leave its work running.
  Drain host writes before unmounting storage they can still reach by path.
- Destroy environments before their shared runtimes and destroy the process launcher after the runtimes.

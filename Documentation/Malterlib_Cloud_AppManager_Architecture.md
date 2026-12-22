# AppManager Architecture

How the sources in `Apps/AppManager/Source` divide the work.

## State ownership

`CAppManagerActor` owns the application records and state database. Its `CActorInternal` components share the containing
actor's context, so a change can check application and environment state in the same turn. `CEnvironmentManager` owns the
environment records and lifecycle flags. Instance actors report events to the manager. A suspended check can resume after
another call has changed the state, so check synchronously when the next operation relies on the result.

- **A part** is a struct on the thread of the AppManager actor, derived from `CActorInternal`. Use one for state that is checked and then
  changed together with application state in one actor turn, such as whether an environment admits an update.
- **An actor** has its own state and talks to something outside the AppManager: a virtual machine or a package
  manager. An actor never decides from a copy of application or environment state, since the copy can be old when it is used. The exception is
  `CEnvironmentActor`, which keeps the settings that its start began to prepare: a later change applies at the next start.

| Directory | Responsibility |
| --- | --- |
| `Environment` | Host-side lifecycle, agent connections and environment settings |
| `EnvironmentAgent` | Agent-side process, storage and script operations |
| `EnvironmentTypes` | Instance actors and shared container runtimes |
| `Scripts` | Embedded scripts and runtime configuration templates |

| Actor | Does |
| --- | --- |
| `CEnvironmentActor` | One start of an environment. `CLocalEnvironmentActor` and `CVMEnvironmentActor` implement it |
| `COSDependencyInstallerActor` | Installs OS packages, and gives turns to use the package manager |
| `CProcessLauncherActor` | Runs commands, so that a shutdown can end them |

## Instance and runtime lifetime

The manager creates an instance actor with the settings from that start. It checks storage, mounts and cancellation after
preparation and before calling `f_Launch`. Save the container launch ID and ticket-request token before creation so a
container that survives AppManager can reconnect using those values.

| Directory | Contents |
| --- | --- |
| `Apps/AppManager/Source` | Applications, updates, the command line, the remote interfaces and the parts that aren't about environments |
| `Environment` | `CEnvironmentManager`, with one file for each concern, such as starting, stopping or removing environments |
| `EnvironmentTypes` | The environment actors and what they need |
| `EnvironmentAgent` | `CEnvironmentAgentRole` |
| `Scripts` | The scripts for environments and OS packages, which are embedded in the executable. They take their values as arguments, except the password of `VMAgent_SSHAskPass.sh`, which is in its environment, and the connect settings of `VMAgent_Install.sh`, which hold a ticket and are a staged file |

A command-line window client owns the VM it boots. Reserve the bundle through the handoff so another start cannot use it
concurrently. Direct host-side force-stop requires an instance AppManager owns.

For every start, `CEnvironmentManager` installs the agent files, and adds the listen address if the environment runs in a guest. It then
creates an environment actor with the settings that the environment has at that point, and destroys the actor when the instance is
stopped. It calls the actor in this order, and saves the state that the actor returns before it goes on:

1. `f_Prepare` refuses a start that can't work, and prepares the storage and the instance.
2. `f_Launch` starts the process or virtual machine.
3. `f_SetupAgent`, unless the agent has connected by then, installs the agent in a virtual machine, and tells how long to wait for the
   agent to connect.

What depends only on the settings of an environment, such as whether its applications run in a guest, comes from
`CEnvironmentSettings::f_Traits`. Use the traits instead of testing the type.

## Rules to Keep

- `CEnvironmentManager` alone owns the lifecycle flags of an environment. The actors report events to it.
- Host work that an environment must wait for, such as installs, file applies and scripts, holds a `CEnvironmentLease` for as long as it
  runs. Taking the lease and checking that the environment admits the work happen in the same actor turn. The waits also cover
  applications in progress, agent updates and agent configurations, which the environment tracks itself.
- A check that must still hold when the next statement runs belongs in a plain function. The result of a coroutine that suspended
  resumes its caller through the actor queue, so other calls can run in between.
- Data removal is recorded before anything is deleted, so an environment with partly deleted data doesn't start.
- Everything that can take time must end at shutdown, which has 90 seconds in total. Launch commands through the
  `CProcessLauncherActor` that `CShutdownController::f_Launcher` returns, and register other work with the `f_RegisterAbort` or
  `f_EndAtShutdown` of the controller. Some parts launch processes themselves. Applications, update scripts, the agent process, the VM
  agent installer and the VM window host end theirs when the application, script or environment is stopped or aborted. A shutdown doesn't
  end the scripts for encryption and limits. The comment at `CAppManagerActor::fp_StopApp` lists the deadlines.
- At a destroy the environments go first and the process launcher last, since each uses the next.

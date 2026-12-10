# AppManager Launch Environments

The AppManager can launch the applications it manages in a launch environment instead of directly on the host: a
container or a virtual machine that isolates the application from the host and from other applications, or a local
environment that runs the same machinery on the host without isolation. The isolation of containers has limits that
the threat model describes: they share the default network of their runtime unless configured otherwise, a network of
their own still reaches the services of the host unless its firewall blocks them, and Colima environments share one
VM. An application names its environment in its launch environment setting; without one it runs on the host as
before. Several applications can share an environment.

Environments are managed entities of their own, next to applications. They are added, changed, started, stopped,
restarted and removed through the command line and the remote API, with permissions per command and per environment.
Assigning an application to an environment runs it there, so it needs access to the environment as well as to the
application. Naming an agent or parent application for an environment needs access to that application; the default
agent needs none: the AppManager's own distribution for the guest platform of a container or VM, and a copy of the
running AppManager for a Local environment. The settings that reach
past the environment boundary need the host access permission of the AppManager: extra mounts and extra runtime
arguments of containers, container networks other than bridge, default and none, like the host network, the network
of another container or a named network, and the OS dependencies of a Local environment, which install on the host.
Only Docker on Linux runs agents without a network (see the threat model). Settings of the host that restart
environments to apply them, like the Colima and VM settings, need access to each environment they restart that runs
when the change is made. So do adding or removing a Colima environment and changing the extra mounts, parent application
or runtime of one, which change the directories that the Colima VM shares: the next start of a Colima environment, or the next
`--environment-pull` of one, applies them by restarting the Colima VM with every Colima environment running in it,
even when the pull then fails. The restart waits for the starts, image pulls and container removals of Colima
environments that are in progress, and those that begin while it runs wait for it to end.

## Environment types

- **Local** runs the environment agent as a child process on the host. It isolates nothing and exists to exercise
  the agent machinery without a container runtime or a hypervisor, in tests and for development. Its agent runs with
  the privileges of the AppManager.
- **Container** runs the agent as the main process of a persistent Linux container, one container per environment.
  The runtime is Docker on Linux hosts. On macOS hosts it is the Apple container runtime, the default, which runs
  each container in a lightweight VM, or Colima, which runs Docker in a VM that the AppManager owns. A stopped
  container is reused on the next start, so changes inside it, like OS updates, survive restarts; a change of the
  settings the container was created with replaces it with a new one when the environment next starts, so a running
  environment applies it with `--environment-restart`, and `--environment-pull` replaces it too.
  `--environment-pull` pulls first and keeps the container when the pull fails; after a successful pull it removes the
  old container, and a stopped environment gets its new container when it next starts. The exception is a pull of a
  Colima environment that first restarts the Colima VM to apply changed shares: that restart starts the running
  environment again while the pull runs, and when its own settings changed, as with its extra mounts, that start
  replaces its container whatever the result of the pull, so a failed pull doesn't keep the old container. A settings
  change instead
  removes the old container with its writable file system first, and then tries to pull the newest image, which falls
  back to the image the host already has, so a changed image that the host doesn't have yet needs the registry. The application data in the data
  storage survives the replacement. Containers use the default network of the runtime unless
  they are configured for another, so on a Docker host they share its default bridge with the other containers
  there; see the threat model. The guest host names of VM guests, and of Docker containers that don't share the host
  name of the host or of another container, like those on the host network, are made from the name of the host computer and the environment, apart
  from the container names that `docker` commands take: a container takes a new computer name when it is next created
  and a VM guest when its agent next starts after the host set it up. The Apple container runtime names the guest host after the
  container, since it keeps the agent from renaming it.
- **VM** runs a macOS guest through Virtualization.framework on Apple silicon hosts with macOS 26 or later and an
  AppManager built with the macOS 26 SDK or later, which the isolated network of the guest needs. The guest boots from an image
  bundle that the AppManager creates from a macOS restore image, which also holds first-boot provisioning: an
  account with Remote Login that the host uses to install the agent as a daemon in the guest. The provisioning needs a
  macOS 27 host and restore image, and an AppManager built with the macOS 27 SDK. Without it, set with an empty `--provision-username`, the guest is set up by hand
  with `--environment-window`, and the environment starts only with an agent it installed while the image had
  provisioning. A VM can also be shown
  in a window: `--environment-window` stops a running VM and hosts it in the command line client, which must run in a
  graphical session on the host since it opens the image bundle there, and the VM window setting starts a
  separate window host when a graphical session is available. Each VM gets a network of its own that reaches the
  internet over IPv4, but not the host, the networks the host is connected to, other private and link-local networks
  or other guests; only the host can open connections to the guest. Until the host knows its own networks, the guest
  can only use DHCP and DNS and reply to connections the host opened. Networks with public addresses that the host
  only routes to, like static routes or the prefixes of a split-tunnel VPN, stay reachable like the rest of the
  internet.

The types differ mainly in where application files live, how the agent connects and how the environment stops. A
VM stops through a shutdown that a connected agent starts in the guest, since a host-side stop request can turn into
a confirmation dialog in a guest with a logged-in user; a VM that the AppManager runs gets a host-side stop when the
guest doesn't shut down.

## The environment agent

The agent inside an environment is the AppManager itself, running in agent mode. It launches, supervises and
relaunches the applications of its environment, creates their accounts, runs their scripts, installs their OS
dependencies and reports their status to the host. It skips the host-only parts of the AppManager, like the key
manager, version manager and coordination with other AppManagers. Agent executables for other platforms than the
host's are installed as applications of their own, one per platform, and kept current by the normal update pipeline;
an environment names the application that provides its agent. A container or VM guest on the host's platform uses
the self-update source of the host by default, so without one, added with `--application-enable-self-update`, its
environment doesn't start until `--agent-application` names another application that provides the agent.

Host and agent talk through distributed actors:

- The host publishes an interface that agents call to register, report application states, request connection
  tickets for their applications and request restarts of their environment.
- The agent gives the host an interface of its own when it registers, which the host calls to configure the agent,
  launch and stop applications, run scripts, stage and apply application files and shut the environment down. The
  agent doesn't publish it, so only its host can call it.

An agent first connects with a ticket, which makes the host trust it; after that it reconnects without one and
registers with the launch ID the host keeps for it. Local and container agents get the ticket through the same
handshake on their standard streams that every launched distributed application uses; a VM agent has no attached
streams, and the host writes its connection settings and ticket into the guest over SSH. Distributed applications in
an environment register directly with the host AppManager, and the agent requests the tickets that make the host
trust them.

A VM guest can't reach the host over its network, so the host forwards a virtio socket port to the environment
listen, a Unix domain socket on the host, and the agent forwards a socket at the same path in the guest to that
port. The agent and the applications of the environment connect to that socket, and the tickets name the same
path on both sides.

Both interfaces have protocol versions of their own. Host and agent negotiate the newest version both support when
they connect, and the newer side checks the negotiated version before it calls anything the older side doesn't
have. Each side refuses peers older than its minimum version, and both interfaces have a single version so far, so
host and agent have to come from releases with the same interface versions.

## Application storage

An application keeps its files in one of two places, chosen by its environment:

- **Host storage**: the application directory on the host, as for applications that run on the host. Local
  environments use it. Updates and backups work on the host directory.
- **Environment-managed storage**: data storage of the environment, where the agent creates the application
  directories. Containers and VMs use it. The host stages the files of an update in host storage of its own and
  transfers them into the environment, where the agent applies them; application backups aren't supported.

The data storage of a container on a Linux host is a directory of the environment storage on the host, mounted
read-write into the container, so it shares the file system of the host applications. On macOS hosts it is a disk
image that the Colima VM mounts, or a volume of the Apple container runtime, and a VM has a data disk. The host
creates the data storage and deletes it, with the environment stopped; installs and updates reach inside it only
through the agent. Only the
runtime that created a volume reaches it, so the runtime of an environment doesn't change while its volume exists.
A VM also boots the writable system disk of its image bundle, which keeps what earlier guests wrote to it: an image
bundle serves one environment at a time, and an environment that must not see what another guest wrote gets a fresh
one. The data disk belongs to the environment, not to the image bundle, so a VM given a fresh bundle still mounts
what earlier guests of the environment wrote there; a clean guest also needs an environment name without storage,
like a new name or one whose environment was removed with `--delete-application-data`.

Each container also mounts a read-only agent directory with the agent executable and its deployment settings, which
only the host writes. The host installs a new agent beside the running one and switches to it with a rename, so the
container never sees a partial update; the container runs the new agent when it restarts. The AppManager state of
the agent, like its trust database, logs and state, lives in the data storage.

The storage of an application can't change while it is installed, so an application moves only between the host and
Local environments, which share host storage. The installs and updates of the AppManager never bring files that a
container or VM could change back to the host or to another environment, other than through an image bundle that the
next VM boots. Writable extra mounts, which need the host access permission, and backup rules of a parent application
that take environment storage, which a caller allowed to change the settings of that application configures, do share
such files, as the sections below describe.

The AppManager keeps environment storage in `.Environment` and VM images in `.VMImages` directories, in its root
directory and in application directories, names that no application can take. An environment can have a parent
application. Its storage, and the images of its VMs, then live in the directory of that application, which on Linux
hosts can be encrypted: the environment starts only once the encryption is open, and stops before it closes. The
encryption covers the data storage that the container mounts, but not the writable file system of the container
itself or the volumes that its image declares, which the runtime keeps in its own storage; a container that must not
keep writes outside its data storage runs with `--container-read-only`, an image without volumes and no writable
extra mounts, also none in the extra runtime arguments. The output of the container, which holds the log of its
agent, stays outside the encryption in the logs of the runtime, like with the `json-file` logging driver of Docker,
and in the log of the AppManager. A container with
extra mounts from `--container-extra-mounts` in the directory of an encrypted application also stops before that
encryption closes and starts only once it is open; mounts in the extra runtime arguments aren't tracked. The parent
application can't be removed while an environment stores data in it. The backups of every application leave out what the
`.Environment` and `.VMImages` directories hold at every depth of its directory, which covers those of its child
applications, also of removed ones, the storage that a removed environment keeps and images no environment uses yet;
a backup can keep the directories themselves, empty.
A backup include rule of the application that maps these directories to another destination doesn't back them up
reliably: a new backup takes them, but later changes to them don't reach the backup. Like any rule that maps files to
another destination, it fails the backup when another include rule also takes those files. It also copies data that guests
write into the backup, so such a rule must not map them where guest data must stay out of host backups. On macOS
hosts a container environment with a parent application needs the Colima runtime, since the Apple container runtime
keeps its volumes outside the directory of the application.

Removing an application or an environment keeps the data in environment-managed storage, which an environment
added again with the same name, parent application and container runtime uses. A package added again with the same
name is refused unless it is added with `--force-install` while its files are there. The data is deleted only when the
removal is given `--delete-application-data`, which for an environment deletes its storage with the data of its
container or VM, but not the image bundle of a VM with its system disk, and a removal that can't delete it fails and
keeps the application or environment, so it can be retried; a forced application removal only warns. An environment
whose data a removal began deleting doesn't start until a removal with `--delete-application-data` finishes, since
part of its data can be gone. Forced or not,
a removal with `--delete-application-data` also keeps an application in a container or VM that doesn't stop. Only the
agent can delete the data of an application, so deleting it starts its container or VM, also one that was stopped
manually, which the last deletion then tries to stop again. Removing a container environment removes its container either way,
with the changes in its file system outside the storage, like installed OS updates. Docker keeps the volumes that its image declares, also when the
removal deletes the application data. The remote API offers the same choice for applications, but removes
environments without deleting their data; deleting it then takes adding the environment again with the same name,
parent application and container runtime and removing it with `--delete-application-data`.

## Lifecycle

- An environment starts when an application in it needs to run, or at AppManager startup when it starts
  automatically. An environment whose parent application is encrypted starts only once the encryption is open, which
  starts it then if it starts automatically or an application in it needs to run.
- A manual stop wins over automatic starts: an environment stopped manually stays stopped, also for application
  starts and update scripts that need it, until it is started or restarted manually. Deleting application data and
  opening the VM window boot it without ending the manual stop. A stop or restart waits until the
  operations in the environment are idle, but for a container or VM at most an hour for the operations that only
  wait for its guest, like update scripts in it. The file applies of updates are waited for until they end, within
  their own timeout of an hour, since a stopped apply leaves the application without complete files. When other
  operations keep it busy for an hour, not counting the time spent waiting for file applies, the stop or restart fails.
  Closing the encryption of a parent application, or of an application that the extra mounts of a container are in,
  stops those environments without waiting for them to be idle, only for the file applies of installs and updates and
  the OS updates of their agents, and not at all during a shutdown, so other work in them that must finish needs the
  environment stopped first. In a container or VM, one hour from the start of the close bounds the waits for OS updates
  and the start of new file applies; a file apply that already runs keeps its own timeout of an hour, so the close can
  wait longer than that hour. The close also waits for the
  adds and updates that download or unpack the files of an application into the storage of those environments on the
  host, also when the environment is already stopped, until they end, outside that hour and without a bound of its own;
  during a shutdown it waits only until the graceful deadline, and keeps the encryption open when one still runs then.
- Stopping an environment stops its applications through the agent first. When the agent is lost, the host clears
  the launches in the environment, stops it and retries the applications later. The host can't stop a VM in the
  window of a command line client without its agent: close the window, and start the environment if it doesn't
  start by itself.
- An AppManager shutdown, also the one before a host reboot, doesn't wait for the work in its environments, since
  everything it waits for must end within the 90 seconds after which it ends its host connections, the agent
  connections included. It cancels the running application updates, except a replacement of the files of an
  application on the host that has begun, ends the version downloads, the container image pulls, the starts of the
  Colima VM, the OS dependency installs and update scripts that run on the host with their processes, the automatic OS
  updates of its own host monitor, and the waits of launches for their applications to register and start, and refuses
  updates, installs, starts, update scripts and OS updates in the guests that start later. A post-update script that
  it ends or refuses fails like a script that fails by itself, which leaves the application free to launch. After it
  paused the reporting to CloudManager, for at most 10 seconds, it
  stops the environments while it stops the applications: the applications in an environment stop through its agent,
  and a VM shuts down from inside. That ends the updates, installs, update scripts and OS updates that run in an
  environment, but an update that got the reply of the agent that it applied the files before the environment stopped
  still saves the new version of the application. When the stop ends the agent connection before that reply arrives,
  the files can be new while the application keeps its old version and is blocked from launching until an update
  replaces its files again. The applications that running updates don't involve stop at once, the others once the updates end. The
  graceful part of the shutdown ends at five-sixths of the shutdown timeout, 75 of 90 seconds. An update that still
  replaces the files of an application on the host then stops before its next file, which leaves the application
  blocked from launching until an update replaces its files again. Environments that still stop then, or whose stop
  failed, are force-stopped: the connections of their agents and applications are dropped, the containers and the VMs
  the AppManager runs are killed, and the process tree of a Local agent, with its applications, is terminated; a VM in
  the window of a command line client isn't killed. The process trees of the applications on the host that still run
  then, or whose stop failed, are terminated. The force-stops and terminations end at seventeen-eighteenths of the
  shutdown timeout, 85 of 90 seconds, and the calls to applications that still run, like their pre-stops, end with the
  host connections.
- Moving an application into or out of a Local environment stops it, changes its settings and launches it at its
  new place.
- Updates of applications in environment-managed storage are staged inside the environment and applied by the agent.
  The pre and post update, post launch and error scripts of an application in an environment run inside the
  environment, through the agent, as the application's accounts there; only the AppManager's own infrastructure
  scripts run on the host.
- An update of an agent application restarts the environments that use it once they are idle. The self-update source
  of the host, which guests on the host's platform use by default, is the exception: an update that changes its files
  updates and restarts the host AppManager, which shuts down every application and environment of the host like any
  AppManager shutdown, and starts them again as at any startup. A VM open in the window
  of a command line client keeps its old agent: close the window, and start the environment if it doesn't start by
  itself. A VM guest gets the new agent only through the SSH provisioning of its image, so a guest without it keeps its
  old agent.

## OS dependencies and patching

Applications declare the OS packages they need per OS family, and environments with `--os-dependencies` as a plain
list of package names for the OS of their guest. The AppManager installs them on the host for applications whose
executable runs there, and the agent installs them inside the environment before it launches the applications, with
the package manager of the platform: apt, dnf or microdnf, zypper, apk or pacman on Linux and Homebrew on macOS. Dependencies
that match an OS without one fail the installation. On Arch Linux, which supports no partial upgrades, installing a
missing package upgrades the whole system. The dependencies of the AppManager's own distribution are the tools of the
host monitor of its agents, so the host doesn't install them for a self update source, and an agent that can't install them still
launches the applications of its environment. An installation inside a container or VM holds back environment
stops, but not a shutdown, and the launches and scripts that wait for it, for at most an hour. A shutdown ends the
installations that run, with their processes. The next installation runs only the repair of the package manager: on
Debian and Ubuntu, when dpkg was interrupted, which `dpkg --audit` or the numbered entries of `/var/lib/dpkg/updates`
show, `dpkg --configure -a` and then `apt-get -f install`, also when every declared package is installed, and the other package managers install the packages that are still missing. A package
that a package manager counted as installed before its install script finished stays as it is, and a pacman that a
shutdown ended leaves the lock of its database, which pacman refuses to run with, naming the lock, until an
administrator removes it. The host monitor runs the same apt repair when dpkg was interrupted, also when its automatic
update settings call for no update, and then runs only the repair.

Agents in containers and VMs run their own host monitor, configured from the host's automatic update settings: they
patch the environment's OS and ask the host to restart the environment when an update needs it, at the times of the
reboot schedule read in the time zone of the guest, which is UTC in most containers. The host accepts the request only
while its own automatic reboot setting is on; turning the setting off doesn't cancel a restart that waits for the
environment to be idle. Like any environment restart, the restart first stops the
applications that depend on the applications of the environment, wherever they run and whatever their
`--stop-on-dependency-failure` setting. The agent of a read-only container only monitors. Only Ubuntu-based Linux guests
are patched, since the agent counts pending updates with Ubuntu's `apt-check`; other Linux guests report their pending
updates as unknown, and a macOS VM guest publishes no patch status and logs that it doesn't install the updates. An update an agent reports holds back host
reboots and environment stops for at most an hour, and the host refuses updates that start once it stops the
environment, reboots or shuts down. The sensors of applications in a container or VM hold back automatic host
reboots and automatic environment restarts for at most an hour in all, however the guests report them. A manual
environment restart doesn't wait for them, while a manual host reboot is refused as long as anything holds it back,
guests included. The shutdown before a host reboot doesn't wait for the guests: it stops the environments as any
AppManager shutdown does. The AppManager reboots only Linux
hosts, so on macOS hosts what this section says about host reboots doesn't apply, while environment restarts are held
back the same way.
Local agents share the host OS, which the host AppManager patches and reboots, so they get no automatic update
settings.

## Threat model

- **Trusted, out of scope**: the host, its administrator, the AppManager process, its state and its configuration.
  Authenticated API callers are trusted within their permissions; a missing or wrong permission check is a bug.
- **Application packages and their scripts are trusted**: the AppManager doesn't defend an application against its own
  content or update scripts. The scripts of an application in a container or VM environment run inside that
  environment, never on the host.
- **Applications on the host aren't contained from their own account**, also in a Local environment. The operations of
  the host as root in the application directory, like file updates, owner changes and file capabilities, don't follow
  the links that are already below it, but a running process of the account can change the directory while they run.
  A launch sets only the capabilities that permission setup couldn't, and only on files whose contents haven't changed
  since. To contain an application, run it in a container or VM environment.
- **A container or VM environment is a boundary.** The agent runs inside it and is trusted no more than anything else
  in the environment. The host validates everything the agent sends, like paths, names, IDs and sizes, doesn't let
  the agent choose host paths or host accounts, and gives the environment no access to the host or to other
  environments beyond what it needs. A VM guest reaches the host only through its environment listen, over a limited
  number of connections at a time; its network filter drops what it sends to the host, the networks the host is
  connected to, other private and link-local networks and other guests, except DHCP and DNS from its gateway and the
  replies to connections the host opened, and it drops everything else while the networks of the host are unknown.
  A guest reaches the globally routable addresses outside the networks the host is connected to, also on networks
  the host only routes to, so a host that must keep guests away from such internal networks blocks them with a
  firewall. The host applies no application updates inside storage a guest can write, and reads its files only for
  the backups of an application whose include rules map its environment storage elsewhere, though the backups of a
  parent application list its directories; writable extra mounts that the
  host allows expose their files to both. When the agent of a VM doesn't connect after SSH provisioning, the host
  copies the end of the guest's agent log, read over SSH, to its own log. What a guest reports about its applications, like resource needs,
  connection tickets and config files, doesn't affect the host beyond that environment, except that their sensors
  and the OS updates the agent reports hold back host reboots within the limits above, that an application that
  depends on an application in the guest stops when the guest reports that application failed, unless its
  `--stop-on-dependency-failure` setting is off, and that a restart the guest requests while automatic restarts are on
  stops such applications whatever that setting. A compromised root inside a
  guest must not reach the host or other environments.
- The Colima VM is shared by all Colima environments of the host. It shares only their read-only agent directories,
  their data directories and the extra mounts the host allowed them, so a container that escapes into the VM reaches
  those of every Colima environment and the other containers in the VM, but no other host files. Colima
  environments are therefore not isolated from each other; that would take a VM per environment.
- Containers on the default network of their runtime reach the other containers on it, like those of the other
  Docker environments of a Linux host. Separating them takes a network of their own for each, which an administrator
  with the host access permission configures. A network of its own separates a Docker container from its peers, not
  from the host: it still reaches the services of the host and the local network that its network routes to, which
  takes firewall rules of the host to block. A Docker agent on a Linux host reaches its host through a mounted Unix
  socket, so a container whose applications need no network can use the `none` network there; Colima and Apple
  container agents connect over the network.
- A Local environment isn't a boundary: it runs on the host with the privileges of the AppManager.

## Not implemented yet

- Container end-to-end tests on a Linux CI host, and the full application cycles on the container runtimes.
- Network isolation for Colima and Apple containers, whose agents reach the environment listen over the container
  network.
- A web UI for environments; the command line and the remote API are the interface.
- Change notifications for environments; the remote API returns snapshots.
- Coordinated environment restarts after agent updates. An agent application updates with its update group like other
  applications, but each host restarts its environments with the new agent on its own, once they are idle.
- Resource accounting per environment, and per-application resource limits inside environments; the host monitors
  of agents already report the disk space and memory of their guests.
- Distribution of prepared VM image bundles through the version manager.
- Hypervisors other than Virtualization.framework.

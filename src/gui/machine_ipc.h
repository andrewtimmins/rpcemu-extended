/*
  RPCEmu - An Acorn system emulator

  Copyright (C) 2026 Andy Timmins

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation; either version 2 of the License, or
  (at your option) any later version.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

/*
 * machine_ipc - the local transport between the Manager window and a
 * machine running in its own "--managed" process.
 *
 * Two halves, deliberately not VNC/RFB and not any remote-desktop protocol:
 *
 *   - SharedFramebuffer: the video path. The managed child publishes each
 *     completed frame into a memory-mapped region shared with the Manager
 *     process (POSIX shm_open()/mmap(), Windows CreateFileMapping()) - the
 *     Manager reads pixels directly out of it with no socket copy and no
 *     encoding, the same way EmulatorPanel already reads them out of a
 *     buffer that VIDC produced when both lived in one process. Triple-
 *     buffered so a writer can never be observed mid-frame by a reader
 *     without needing a lock on the hot path.
 *
 *   - MachineIpcServer/MachineIpcClient: the control path, a small local
 *     socket (AF_UNIX on Linux/macOS, TCP loopback on Windows, mirroring the
 *     transport selection hostcmd.c and debugcmd.c already use for their own
 *     local control channels). It carries only small fixed-size messages -
 *     input, disc/reset/exit requests, and a handful of status events - never
 *     pixels. Request handlers on the server side call straight into
 *     EmulatorHost's public methods, which are already safe to call from a
 *     foreign thread (see EmulatorHost::PostCommand): the VNC server's own
 *     keyboard/pointer callbacks do exactly this today.
 */

#ifndef MACHINE_IPC_H
#define MACHINE_IPC_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

/* ----------------------------------------------------------------------
 * SharedFramebuffer
 * -------------------------------------------------------------------- */

class SharedFramebuffer {
public:
	/*
	 * Upper bound on any host/guest display mode; sized once so a resize never
	 * needs to remap the segment (which the reader could be touching at the
	 * same time).
	 *
	 * 4K UHD, because that is what a guest negotiates on a 4K host and the
	 * Manager has to show the whole of it. At the 2560x1600 this used to be, a
	 * 3840x2160 desktop lost a third of its width and two fifths of its
	 * height - and, until Publish() learned the source's stride, arrived
	 * sheared into unreadable diagonal bands rather than merely cropped.
	 *
	 * The cost is mostly address space rather than memory: a slot is written at
	 * the frame's OWN width, so a machine in a 800x600 mode touches the first
	 * 1.9MB of each and no more. The exception is Windows, where a pagefile-
	 * backed section is charged to commit in full - about 100MB per running
	 * machine, against 49MB before.
	 *
	 * A frame larger still (a 5K host) is cropped to its top-left corner, which
	 * is a limitation of the preview, not a corruption of it.
	 */
	static constexpr int kMaxWidth = 3840;
	static constexpr int kMaxHeight = 2160;
	static constexpr int kBufferCount = 3;	/* see class comment: lock-free triple buffer */

	SharedFramebuffer() = default;
	~SharedFramebuffer();

	SharedFramebuffer(const SharedFramebuffer &) = delete;
	SharedFramebuffer &operator=(const SharedFramebuffer &) = delete;

	/* Managed child: create a fresh segment. `name` should be unique to this
	   machine's run (see MachineIpcNameFor()). */
	bool CreateNew(const std::string &name);

	/* Manager: map an existing segment created by CreateNew() elsewhere. */
	bool OpenExisting(const std::string &name);

	void Close();
	bool IsOpen() const { return header_ != nullptr; }

	/* Writer side. Copies `width`x`height` (whole-frame; simpler and, for
	   RISC OS resolutions, cheap enough than tracking a dirty rect through
	   shared memory) into the next free slot, then publishes it. A frame
	   larger than kMaxWidth x kMaxHeight is stored as its top-left corner,
	   cropped row by row to what fits. */
	/*
	 * Copies the rows [dirty_top, dirty_bottom) of the frame into the next free
	 * slot and publishes it. An empty or impossible range means the whole
	 * frame, which is what every caller meant before the range existed.
	 *
	 * Only the changed rows are copied, but every published slot still holds a
	 * COMPLETE frame, because ReadInto()/AcquireFront() hand the reader a whole
	 * one. A slot that was not the target of recent frames is behind by the rows
	 * those frames changed, so it carries the union of them and catches up when
	 * it comes round again - see slot_stale_top_ below. Whole-frame copies were
	 * 14.7MB sixty times a second at 2560x1440, on the VIDC thread and inside
	 * video_mutex, for a screen that mostly does not change.
	 */
	/* double_size is VIDC's pixel doubling for the frame (VIDC_DOUBLE_*): the
	   frame is stored at the guest's resolution, and this is how much wider
	   and taller it is shown. */
	void Publish(const uint32_t *pixels, int width, int height, int double_size,
	             int dirty_top, int dirty_bottom);

	/* Reader side. Copies the most recently published frame into `out` and
	   reports its dimensions. Returns false if nothing has been published
	   yet. Safe to call concurrently with Publish() from another process. */
	bool ReadInto(std::vector<uint32_t> *out, int *width, int *height,
	              int *double_size = nullptr) const;

	/*
	 * Reader side, without the copy: a pointer to the newest complete frame,
	 * for a consumer that reads it once and immediately - uploading it to a GPU
	 * texture, say - rather than keeping it.
	 *
	 * Safe for that use because of the triple buffer: the writer publishes into
	 * the slot that is neither front nor prev, so the frame this returns
	 * survives two more Publish() calls before its slot can be reused. It is
	 * NOT safe to hold across a paint or hand to another thread; if the frame
	 * is needed later, copy it with ReadInto().
	 *
	 * Returns false if nothing has been published yet.
	 */
	bool AcquireFront(const uint32_t **pixels, int *width, int *height,
	                  int *double_size = nullptr) const;

private:
	struct Header {
		std::atomic<uint32_t> front_slot;	/* index of the newest complete frame */
		std::atomic<uint32_t> prev_slot;	/* the one before it, kept safe from reuse */
		/* Per-slot, not shared: read only after loading front_slot (with
		   acquire), so a reader always sees the dimensions that go with the
		   exact pixels it is about to copy, never a mismatched pair from a
		   frame published concurrently. */
		std::atomic<uint32_t> slot_width[kBufferCount];
		std::atomic<uint32_t> slot_height[kBufferCount];
		std::atomic<uint32_t> slot_double[kBufferCount];	/* VIDC_DOUBLE_* */
	};

	static size_t TotalSize();
	bool Map(const std::string &name, bool create);

	std::string name_;
	bool owner_ = false;	/* created (vs opened) the segment; unlinks on Close() */
	void *mapping_ = nullptr;
#ifdef _WIN32
	void *file_mapping_handle_ = nullptr;
#else
	int fd_ = -1;
#endif
	Header *header_ = nullptr;
	uint32_t *slots_[kBufferCount] = {};
	uint32_t next_write_slot_ = 0;	/* writer-only, no synchronisation needed */

	/* Writer-only, and deliberately not in the shared header: the reader has no
	   use for them and they must not be something another process can alter.
	   Rows a slot has not been given yet, as [top, bottom). */
	int slot_stale_top_[kBufferCount] = {};
	int slot_stale_bottom_[kBufferCount] = {};
	bool slot_stale_all_[kBufferCount] = { true, true, true };
	int write_width_ = 0;
	int write_height_ = 0;
};

/*
 * A shared-memory segment name unique to one machine run: the data directory
 * hashed, the machine's name, and the owning process's pid. The pid means two
 * launches of the same machine (which machine_lock already refuses) can never
 * collide, and a stale segment from a killed process is unambiguous to spot.
 *
 * Both the machine and the Manager work this out separately, so it is built
 * from the two things each can state exactly rather than from a path one of
 * them has to reconstruct.
 *
 * `pid` must be the pid of the process that called (or will call)
 * CreateNew() - the managed child - not the caller's own pid. The child
 * itself has no other pid to give (pass -1, the default, to use its own, via
 * getpid()/GetCurrentProcessId()); the Manager must instead pass the pid it
 * read back from machine_lock_read_owner() for that machine. Computing this
 * from the caller's own pid on both sides was tried first and does not work:
 * the Manager's pid is never the child's, so the two processes named two
 * different segments and OpenExisting() always failed.
 */
std::string MachineIpcNameFor(const std::string &data_dir,
                              const std::string &machine_name, long pid = -1);

/* ----------------------------------------------------------------------
 * Control channel wire messages
 * -------------------------------------------------------------------- */

enum class IpcRequestType : uint32_t {
	KeyPress,
	KeyRelease,
	MouseMove,		/* arg1=x, arg2=y (absolute, host panel coordinates) */
	MouseMoveRelative,	/* arg1=dx, arg2=dy */
	MousePress,		/* arg1=button mask */
	MouseRelease,		/* arg1=button mask */
	MouseWheel,		/* arg1=dy */
	Reset,
	Restart,
	RequestExit,
	LoadDisc0,		/* path = disc image path */
	LoadDisc1,
	EjectDisc0,
	EjectDisc1,
	CdromDisabled,
	CdromEmpty,
	CdromLoadIso,		/* path = iso path */
	RequestKeyFrame,	/* ask for the current frame to be republished, e.g.
				   right after a Manager tab switches to this machine */

	/*
	 * ★ One verb for every menu command, rather than a verb per command.
	 *
	 * A managed machine never shows its window, so its menu bar - which is
	 * complete, and whose handlers all work - has nothing to hang off and no
	 * way to be reached. The obvious repair is a request type per command,
	 * which is around forty of them, each needing a handler here that
	 * duplicates the one the menu item already has.
	 *
	 * Instead this carries the menu id itself (a MainFrameMenuId, or a
	 * wxID_* such as wxID_ABOUT) in arg1, and the child turns it back into a
	 * menu event aimed at its own frame. The existing handler then runs,
	 * unchanged and unaware that the click came from another process. A
	 * command added to the machine window in future needs nothing here.
	 *
	 * arg2 carries the checked state for a tick-box item, and path carries a
	 * string argument where one is needed - a file the Manager's own dialogue
	 * chose, for instance, since the Manager is the process with a window to
	 * put a dialogue over.
	 */
	MenuCommand,		/* arg1 = menu id, arg2 = check state, path = optional argument */

	/*
	 * Ask the machine what its tick-boxes currently say, so the Manager can
	 * show them correctly. Answered with an IpcEventType::StateReport.
	 */
	RequestState,

	/*
	 * The user ticked "do not show this again" on the full-screen message.
	 * Its own verb rather than a MenuCommand: the setting has no menu item,
	 * and MenuCommand works by sending an event to the menu that owns one.
	 * The machine writes it to its own config, which is the only process that
	 * safely can while it is running.
	 */
	FullscreenMessageOff,

	/*
	 * The Manager's own native window id, so that windows this machine opens can
	 * name it as their owner and be kept in front of it rather than opening
	 * behind it unnoticed. arg1/arg2 are the low and high halves, because a
	 * Windows HWND does not fit in one. Zero means the Manager has none to give
	 * (Wayland, macOS) and the machine falls back to raising its windows.
	 *
	 * See window_owner.h for what is and is not possible per platform.
	 */
	SetOwnerWindow,

	/*
	 * Set the RISC OS screen size. arg1 = width, arg2 = height.
	 *
	 * Its own verb rather than a MenuCommand: that works by sending an event to
	 * the menu item owning the id, and these ids are outside the forwardable
	 * range (main_frame.h). A size needs no id in any case - the machine's own
	 * handler turns the id back into a width and height as its first act.
	 */
	SetScreenSize,		/* arg1 = width, arg2 = height */
};

/*
 * The full-screen message setting, in the state report.
 *
 * Not a menu id - it has none - so a number outside the range wx assigns to
 * them, which ApplyStateReport ignores when it looks the id up as a menu item
 * and picks out by name instead.
 */
constexpr int kStateFullscreenMessage = 100001;

/* Two flags rather than one: pausing is asked for and taken later, and a Pause
   button that greys before the machine has stopped is worse than one that
   stays lit until it has. */
constexpr int kStateDebugPaused = 100002;
constexpr int kStateDebugPauseRequested = 100003;

constexpr int kStateCdromSource = 100004;
constexpr int kStateNetworkIsNat = 100005;

/* The screen sizes this machine can offer, and which one it is set to. Sent
   because the Manager cannot work the list out: which modes RISC OS has refused
   is learned as it happens and lives in the machine's process. Sizes rather than
   menu ids, an index meaning nothing to another process. The list is one value,
   "1920x1080,1600x1200,...", the only non-integer in a report - which an older
   Manager skips, as it does any id it does not know. */
constexpr int kStateScreenModes = 100006;
constexpr int kStateScreenSize = 100007;

struct IpcRequest {
	IpcRequestType type = IpcRequestType::RequestKeyFrame;
	int32_t arg1 = 0;
	int32_t arg2 = 0;
	char path[512] = {};
};

enum class IpcEventType : uint32_t {
	FrameReady,	/* a new frame is in the shared framebuffer */
	Error,		/* path = message */
	Fatal,		/* path = message; the machine is about to exit */
	Quit,		/* the machine has exited (or is about to, cleanly) */
	TitleChanged,	/* path = new machine name, e.g. after Switch Machine */

	/*
	 * What the machine's own tick-box menu items currently say, so the
	 * Manager's copies of them can agree with the machine rather than with
	 * whatever they happened to be set to when it started.
	 *
	 * Carried in path as "id=0|1" pairs separated by spaces, which fits
	 * comfortably and needs no new struct or versioning: an id the Manager
	 * does not recognise is ignored, and one it expects but does not receive
	 * simply keeps its previous value.
	 */
	StateReport,

	/*
	 * How fast the machine is going, sent once a second off its own MIPS
	 * timer rather than asked for: the Manager wants a number that keeps
	 * moving, and polling for one would mean a round trip per second per
	 * machine to learn something the machine has already worked out.
	 *
	 * Carried in path as "mips=12.3 idle=0", in the same
	 * space-separated key=value shape as StateReport and read the same
	 * forgiving way: a key the Manager does not know is ignored, and one it
	 * expects but does not get keeps its previous value. A machine built
	 * before this event existed simply never sends one.
	 *
	 * Frames per second is deliberately not in here. It needs no message:
	 * the machine already announces every frame it draws with a FrameReady,
	 * so the Manager has only to count the ones it receives over the second
	 * between two of these reports.
	 */
	PerfReport,

	/*
	 * The guest's pointer shape, so the Manager can draw it as its panel's own
	 * cursor instead of the machine compositing it into the frame - which is
	 * what takes it off the frame pipeline and lets it track the hand.
	 *
	 * Carried in path as the packed form guest_cursor.h defines: two bits per
	 * pixel plus palette and hotspot, a few hundred bytes for a real pointer, so
	 * it fits the field with room to spare and needs no segment of its own. Sent
	 * only when the shape changes, which is rarely.
	 */
	PointerShapeChanged,

	/*
	 * Ask the Manager showing this machine to bring itself to the front.
	 *
	 * macOS only in practice, and the reason is LaunchServices. A managed
	 * machine runs the application's own bundle executable, so the system counts
	 * it as an instance of RPCEmu Extended even though it never shows a window.
	 * Opening the application again therefore activates that instance instead of
	 * starting a new process, and nothing appears - see
	 * RpcemuApp::MacReopenApp(), which sends this where a Manager is already
	 * attached and starts one where none is.
	 */
	ManagerActivate,
};

struct IpcEvent {
	IpcEventType type = IpcEventType::FrameReady;

	/*
	 * For FrameReady: the rows of the guest's screen that changed, as the
	 * half-open range [dirty_top, dirty_bottom) the emulator's own VideoUpdate
	 * uses. Unused by every other event type.
	 *
	 * Here because without it the Manager had to treat every frame as a whole
	 * new screen: copy it, convert it and resample all of it, measured at 23ms
	 * a frame for a 1920x1080 guest, which is most of a GUI thread and is why
	 * the pointer - handled on that same thread - could only be updated about
	 * thirty times a second. A machine's own window has always had these rows
	 * and has always used them.
	 *
	 * A machine that cannot say, or that really did redraw everything, sends
	 * 0 and the screen height, which is what the Manager did for every frame
	 * before this existed.
	 */
	int32_t dirty_top = 0;
	int32_t dirty_bottom = 0;

	char path[512] = {};
};

/* ----------------------------------------------------------------------
 * MachineIpcServer - runs inside the managed child.
 * -------------------------------------------------------------------- */

class MachineIpcServer {
public:
	MachineIpcServer() = default;
	~MachineIpcServer();

	MachineIpcServer(const MachineIpcServer &) = delete;
	MachineIpcServer &operator=(const MachineIpcServer &) = delete;

	/* Starts listening and returns immediately; the accept/read loop runs on
	   its own thread. `endpoint` is an AF_UNIX path on Linux/macOS, or (on
	   Windows, where AF_UNIX is not usable as a well-known rendezvous the
	   same way) the empty string to request an OS-assigned loopback TCP
	   port, discoverable afterwards via BoundEndpoint(). */
	bool Start(const std::string &endpoint,
	           std::function<void(const IpcRequest &)> on_request);

	void Stop();

	/* What a client should actually connect to: the AF_UNIX path given to
	   Start(), or "tcp:<port>" on Windows. Empty if not listening. */
	std::string BoundEndpoint() const { return bound_endpoint_; }

	/* Thread-safe; callable from any thread (the GUI thread for frame
	   mirroring, the emulator thread's error/fatal/quit callbacks). Drops
	   the event silently if no client is connected - there is nothing
	   useful to do with an event nobody can receive, and the framebuffer
	   itself is unaffected. */
	void SendEvent(const IpcEvent &event);

	/*
	 * Whether a Manager is connected to this machine right now.
	 *
	 * Asked before deciding that "open the application again" means "start a
	 * Manager": one that is already showing this machine should be raised
	 * instead of joined by a second (see IpcEventType::ManagerActivate).
	 */
	bool HasClient() const;

private:
	void AcceptLoop();
	void ClientLoop(int client_fd);

	std::function<void(const IpcRequest &)> on_request_;
	std::thread accept_thread_;
	mutable std::mutex client_mutex_;
	int listen_fd_ = -1;
	int client_fd_ = -1;
	std::atomic<bool> running_{false};
	std::string sock_path_;	/* for unlink() on teardown, POSIX only */
	std::string bound_endpoint_;
};

/* ----------------------------------------------------------------------
 * MachineIpcClient - runs inside the Manager, one per running machine.
 * -------------------------------------------------------------------- */

class MachineIpcClient {
public:
	MachineIpcClient() = default;
	~MachineIpcClient();

	MachineIpcClient(const MachineIpcClient &) = delete;
	MachineIpcClient &operator=(const MachineIpcClient &) = delete;

	/* Connects and starts a background thread reading events. `on_event` is
	   called on that thread; callers touching UI state must hop back to the
	   GUI thread themselves (e.g. via wxCallAfter/CallAfter), exactly as
	   EmulatorHost's own GuiBridge callers already do. */
	bool Connect(const std::string &endpoint,
	             std::function<void(const IpcEvent &)> on_event);

	void Disconnect();
	bool IsConnected() const { return connected_.load(); }

	/* Thread-safe; may be called from the GUI thread freely. */
	void Send(const IpcRequest &request);

private:
	void ReadLoop();

	std::function<void(const IpcEvent &)> on_event_;
	std::thread read_thread_;
	std::mutex send_mutex_;
	int fd_ = -1;
	std::atomic<bool> connected_{false};
};

#endif /* MACHINE_IPC_H */

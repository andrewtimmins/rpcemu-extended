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

/* See machine_ipc.h. */

#include "machine_ipc.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

#include "socket-compat.h"

extern "C" {
#include "vidc20.h"
}

#ifndef _WIN32
#include <sys/mman.h>
#include <sys/un.h>
#endif

/* ----------------------------------------------------------------------
 * SharedFramebuffer
 * -------------------------------------------------------------------- */

size_t SharedFramebuffer::TotalSize()
{
	const size_t header_size = ((sizeof(Header) + 63) / 64) * 64;	/* cache-line align */
	const size_t slot_size = (size_t) kMaxWidth * (size_t) kMaxHeight * sizeof(uint32_t);

	return header_size + (size_t) kBufferCount * slot_size;
}

bool SharedFramebuffer::Map(const std::string &name, bool create)
{
	const size_t total = TotalSize();
	const size_t header_size = ((sizeof(Header) + 63) / 64) * 64;
	const size_t slot_size = (size_t) kMaxWidth * (size_t) kMaxHeight * sizeof(uint32_t);
	void *mem = nullptr;

#ifdef _WIN32
	const std::string full = "Local\\" + name;
	HANDLE handle;

	if (create) {
		handle = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
		    0, (DWORD) total, full.c_str());
	} else {
		handle = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, full.c_str());
	}
	if (handle == nullptr) {
		return false;
	}
	mem = MapViewOfFile(handle, FILE_MAP_ALL_ACCESS, 0, 0, total);
	if (mem == nullptr) {
		CloseHandle(handle);
		return false;
	}
	file_mapping_handle_ = handle;
#else
	const std::string full = "/" + name;	/* shm_open names begin with one */
	int flags = create ? (O_CREAT | O_RDWR | O_EXCL) : O_RDWR;
	int fd = shm_open(full.c_str(), flags, 0600);

	if (fd < 0 && create && errno == EEXIST) {
		/* A segment from a previous run of this pid survived somehow (the
		   name already includes the pid, so a genuine collision would mean
		   pid reuse racing us, vanishingly unlikely) - clear it rather than
		   fail outright. */
		shm_unlink(full.c_str());
		fd = shm_open(full.c_str(), O_CREAT | O_RDWR | O_EXCL, 0600);
	}
	if (fd < 0) {
		return false;
	}
	if (create && ftruncate(fd, (off_t) total) != 0) {
		close(fd);
		shm_unlink(full.c_str());
		return false;
	}
	mem = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);	/* the mapping keeps the segment alive; the fd is not needed after mmap */
	if (mem == MAP_FAILED) {
		if (create) {
			shm_unlink(full.c_str());
		}
		return false;
	}
#endif

	name_ = name;
	owner_ = create;
	mapping_ = mem;
	header_ = reinterpret_cast<Header *>(mem);

	uint8_t *base = reinterpret_cast<uint8_t *>(mem);
	for (int i = 0; i < kBufferCount; i++) {
		slots_[i] = reinterpret_cast<uint32_t *>(base + header_size + (size_t) i * slot_size);
	}

	if (create) {
		/*
		 * The header is treated as already-constructed atomics laid directly
		 * over shared memory rather than placement-newed: std::atomic<uint32_t>
		 * has the same object representation as uint32_t on every mainstream
		 * platform this builds for, which is the ordinary way atomics are used
		 * in a cross-process shared segment. Every field gets an explicit
		 * starting value through the atomic API below (no reliance on the
		 * segment's initial zero-fill from the OS).
		 */
		header_->front_slot.store(0, std::memory_order_relaxed);
		header_->prev_slot.store(kBufferCount - 1, std::memory_order_relaxed);
		for (int i = 0; i < kBufferCount; i++) {
			header_->slot_width[i].store(0, std::memory_order_relaxed);
			header_->slot_height[i].store(0, std::memory_order_relaxed);
		}
	}

	return true;
}

bool SharedFramebuffer::CreateNew(const std::string &name)
{
	Close();
	return Map(name, true);
}

bool SharedFramebuffer::OpenExisting(const std::string &name)
{
	Close();
	return Map(name, false);
}

void SharedFramebuffer::Close()
{
	if (mapping_ != nullptr) {
#ifdef _WIN32
		UnmapViewOfFile(mapping_);
#else
		munmap(mapping_, TotalSize());
#endif
		mapping_ = nullptr;
	}
#ifdef _WIN32
	if (file_mapping_handle_ != nullptr) {
		CloseHandle((HANDLE) file_mapping_handle_);
		file_mapping_handle_ = nullptr;
	}
	/* Windows frees the mapping's backing store automatically once every
	   handle to it is closed, so there is nothing analogous to shm_unlink()
	   to do here even for the owner. */
#else
	if (owner_ && !name_.empty()) {
		const std::string full = "/" + name_;

		shm_unlink(full.c_str());
	}
#endif
	header_ = nullptr;
	for (int i = 0; i < kBufferCount; i++) {
		slots_[i] = nullptr;
	}
}

SharedFramebuffer::~SharedFramebuffer()
{
	Close();
}

void SharedFramebuffer::Publish(const uint32_t *pixels, int width, int height,
                                int double_size, int dirty_top, int dirty_bottom)
{
	if (header_ == nullptr || pixels == nullptr || width <= 0 || height <= 0) {
		return;
	}

	/*
	 * The source's own row length, kept before the crop below can change what
	 * this stores. The caller's rows sit at this pitch whatever ends up in the
	 * slot, so the copy has to step the source by it - the two differ exactly
	 * when the frame is wider than a slot.
	 */
	const int src_width = width;

	if (width > kMaxWidth) {
		width = kMaxWidth;
	}
	if (height > kMaxHeight) {
		height = kMaxHeight;
	}

	/*
	 * An empty or impossible range is the whole frame, which is what every
	 * caller meant before the range existed. A frame taller than a slot brings
	 * a range that runs past its end, so the rows are held to what is stored:
	 * cropping the picture must not decide which rows get copied.
	 */
	if (dirty_top < 0 || dirty_bottom <= dirty_top) {
		dirty_top = 0;
		dirty_bottom = height;
	}
	if (dirty_top > height) {
		dirty_top = height;
	}
	if (dirty_bottom > height) {
		dirty_bottom = height;
	}

	/* New geometry: nothing any slot holds is usable. */
	if (width != write_width_ || height != write_height_) {
		write_width_ = width;
		write_height_ = height;
		for (uint32_t i = 0; i < kBufferCount; i++) {
			slot_stale_all_[i] = true;
		}
	}

	const uint32_t front = header_->front_slot.load(std::memory_order_relaxed);
	const uint32_t prev = header_->prev_slot.load(std::memory_order_relaxed);
	uint32_t target = 0;

	/* Triple buffering: write into whichever slot is neither the published
	   frame nor the one before it, so a reader mid-copy of either is never
	   overwritten underneath it. With three slots there is always exactly
	   one such slot free. */
	for (uint32_t i = 0; i < kBufferCount; i++) {
		if (i != front && i != prev) {
			target = i;
			break;
		}
	}

	/* What this slot owes, on top of what this frame changed. */
	int copy_top = dirty_top;
	int copy_bottom = dirty_bottom;

	if (slot_stale_all_[target]) {
		copy_top = 0;
		copy_bottom = height;
	} else if (slot_stale_bottom_[target] > slot_stale_top_[target]) {
		if (slot_stale_top_[target] < copy_top) {
			copy_top = slot_stale_top_[target];
		}
		if (slot_stale_bottom_[target] > copy_bottom) {
			copy_bottom = slot_stale_bottom_[target];
		}
	}
	slot_stale_all_[target] = false;
	slot_stale_top_[target] = 0;
	slot_stale_bottom_[target] = 0;

	{
		const size_t stored = (size_t) width;
		const size_t rows = (size_t) (copy_bottom - copy_top);

		if (rows != 0 && src_width == width) {
			/* The ordinary case: rows are the same length on both sides, so
			   the whole span is one contiguous copy. */
			const size_t offset = (size_t) copy_top * stored;

			std::memcpy(slots_[target] + offset, pixels + offset,
			    rows * stored * sizeof(uint32_t));
		} else if (rows != 0) {
			/*
			 * Cropping a frame wider than a slot: row by row, stepping the
			 * source by ITS width.
			 *
			 * Copying the span in one go here instead is what made a 3840-wide
			 * guest reach the Manager as diagonal bands of nonsense: with the
			 * cropped width taken as the source's pitch too, every row was
			 * drawn from 1280 pixels further along the frame than it belonged,
			 * and the picture sheared a whole tile every few rows.
			 */
			uint32_t *dst = slots_[target] + (size_t) copy_top * stored;
			const uint32_t *src = pixels + (size_t) copy_top * (size_t) src_width;

			for (size_t y = 0; y < rows; y++) {
				std::memcpy(dst, src, stored * sizeof(uint32_t));
				dst += stored;
				src += (size_t) src_width;
			}
		}
	}

	/* Every other slot is now behind by the rows this frame changed. */
	for (uint32_t i = 0; i < kBufferCount; i++) {
		if (i == target) {
			continue;
		}
		if (slot_stale_bottom_[i] > slot_stale_top_[i]) {
			if (dirty_top < slot_stale_top_[i]) {
				slot_stale_top_[i] = dirty_top;
			}
			if (dirty_bottom > slot_stale_bottom_[i]) {
				slot_stale_bottom_[i] = dirty_bottom;
			}
		} else {
			slot_stale_top_[i] = dirty_top;
			slot_stale_bottom_[i] = dirty_bottom;
		}
	}

	header_->slot_width[target].store((uint32_t) width, std::memory_order_relaxed);
	header_->slot_height[target].store((uint32_t) height, std::memory_order_relaxed);
	header_->slot_double[target].store((uint32_t) double_size, std::memory_order_relaxed);
	header_->prev_slot.store(front, std::memory_order_relaxed);
	/* Release: publishes the memcpy above and the two stores just before it
	   together with the slot index, so a reader that acquires front_slot and
	   then reads slot_width/slot_height[front] is guaranteed to see the pixels
	   and dimensions that go together, never a mix of an old buffer with new
	   dimensions or vice versa. */
	header_->front_slot.store(target, std::memory_order_release);
}

bool SharedFramebuffer::ReadInto(std::vector<uint32_t> *out, int *width, int *height,
                                 int *double_size) const
{
	if (header_ == nullptr) {
		return false;
	}

	const uint32_t front = header_->front_slot.load(std::memory_order_acquire);

	/* Bounds-checked for the reason given in AcquireFront(). */
	if (front >= (uint32_t) kBufferCount) {
		return false;
	}

	const uint32_t w = header_->slot_width[front].load(std::memory_order_relaxed);
	const uint32_t h = header_->slot_height[front].load(std::memory_order_relaxed);

	if (w == 0 || h == 0) {
		return false;
	}

	const size_t count = (size_t) w * (size_t) h;
	out->resize(count);
	std::memcpy(out->data(), slots_[front], count * sizeof(uint32_t));
	*width = (int) w;
	*height = (int) h;
	if (double_size != nullptr) {
		*double_size = (int) (header_->slot_double[front].load(std::memory_order_relaxed) &
		                      VIDC_DOUBLE_BOTH);
	}
	return true;
}

bool SharedFramebuffer::AcquireFront(const uint32_t **pixels, int *width, int *height,
                                     int *double_size) const
{
	if (header_ == nullptr) {
		return false;
	}

	/* Acquire, as ReadInto does: the dimensions are per-slot, so loading them
	   after this gives the pair that belongs to these exact pixels. */
	const uint32_t front = header_->front_slot.load(std::memory_order_acquire);

	/* front comes out of memory another process writes, so it is checked
	   before it is used as a subscript. A machine that has died or been
	   killed part way through a publish can leave anything here, and
	   slots_[] is an array in THIS process - an out-of-range read of it
	   hands back a wild pointer that the caller then reads a whole frame
	   through. */
	if (front >= (uint32_t) kBufferCount) {
		return false;
	}

	const uint32_t w = header_->slot_width[front].load(std::memory_order_relaxed);
	const uint32_t h = header_->slot_height[front].load(std::memory_order_relaxed);

	if (w == 0 || h == 0) {
		return false;
	}

	*pixels = slots_[front];
	*width = (int) w;
	*height = (int) h;
	if (double_size != nullptr) {
		*double_size = (int) (header_->slot_double[front].load(std::memory_order_relaxed) &
		                      VIDC_DOUBLE_BOTH);
	}
	return true;
}

/* FNV-1a rather than std::hash, which is only required to agree within one
   execution - and this name is arrived at separately by two processes. */
static uint32_t NameHash(const std::string &s)
{
	uint32_t h = 2166136261u;

	for (unsigned char c : s) {
		h = (h ^ c) * 16777619u;
	}
	return h;
}

std::string MachineIpcNameFor(const std::string &data_dir,
                              const std::string &machine_name, long pid)
{
	/* Enough to tell machines apart at a glance. */
	static const size_t kMaxNameChars = 32;

	/*
	 * The shortest whole-name limit of any platform this builds for, less the
	 * one-character separator Map() prepends.
	 *
	 * macOS is the binding constraint, by a long way: shm_open() takes
	 * PSHMNAMLEN - 31 characters INCLUDING that separator - and fails with
	 * ENAMETOOLONG past it, where Windows allows MAX_PATH and Linux NAME_MAX.
	 * This limit used to be reasoned about against MAX_PATH alone, so the
	 * readable form below went over macOS's for ordinary machine names and
	 * shm_open() failed. CreateNew() then returned false and the machine ran
	 * with no display anywhere, its one diagnostic a log line in the managed
	 * child's log that the Manager never puts in front of anybody.
	 *
	 * Enforced on every platform rather than under an #ifdef, so it cannot be
	 * quietly re-broken on the platforms that would not complain.
	 */
	static const size_t kMaxTotalChars = 30;

	const uint32_t h = NameHash(data_dir);
	const std::string shown = machine_name.substr(0, kMaxNameChars);
	char buf[128];

	if (pid < 0) {
#ifdef _WIN32
		pid = (long) GetCurrentProcessId();
#else
		pid = (long) getpid();
#endif
	}

	/* The hash covers the data directory alone: names are unique within one,
	   and two RPCEmus on different --datadir trees can each hold a machine of
	   the same name. */
	std::snprintf(buf, sizeof(buf), "rpcemu-fb-%08lx-%s-%ld",
	    (unsigned long) h, shown.c_str(), pid);

	if (std::strlen(buf) <= kMaxTotalChars) {
		return std::string(buf);
	}

	/*
	 * Too long to spell out here, so the machine's name goes into the hash
	 * rather than the text. The hash covers the same TRUNCATED name the
	 * readable form shows, keeping the property that form has: two machines
	 * whose names differ only past the cut share a segment name, the pid tells
	 * them apart, and machine_lock means only one of them is running anyway.
	 *
	 * A distinct prefix, so a compact name can never collide with a readable
	 * one. Worst case is 6 + 8 + 1 + 8 = 23 characters, with the pid printed in
	 * hex and even a 32-bit pid allowed for.
	 */
	std::snprintf(buf, sizeof(buf), "rpcfb-%08lx-%lx",
	    (unsigned long) NameHash(data_dir + '\n' + shown),
	    (unsigned long) pid);
	return std::string(buf);
}

/* ----------------------------------------------------------------------
 * Small I/O helpers shared by the server and client sides.
 * -------------------------------------------------------------------- */

namespace {

bool SendAll(int fd, const void *buf, size_t len)
{
	const uint8_t *p = static_cast<const uint8_t *>(buf);
	size_t sent = 0;

	while (sent < len) {
		const int n = (int) send(fd, (const char *) p + sent, (int) (len - sent), MSG_NOSIGNAL);

		if (n > 0) {
			sent += (size_t) n;
			continue;
		}
		if (n < 0 && (sock_errno() == SOCK_EWOULDBLOCK || sock_errno() == SOCK_EAGAIN ||
		              sock_errno() == SOCK_EINTR)) {
			struct pollfd pfd;
			pfd.fd = fd;
			pfd.events = POLLOUT;
			pfd.revents = 0;
			poll(&pfd, 1, 1000);
			continue;
		}
		return false;
	}
	return true;
}

/* Reads exactly `len` bytes, polling in short bursts so `keep_running` (set
   to false by Stop()/Disconnect() on another thread) is noticed promptly
   without needing to interrupt a blocking recv(). */
bool RecvExact(int fd, void *buf, size_t len, const std::atomic<bool> *keep_running)
{
	uint8_t *p = static_cast<uint8_t *>(buf);
	size_t got = 0;

	while (got < len) {
		if (keep_running != nullptr && !keep_running->load()) {
			return false;
		}

		struct pollfd pfd;
		pfd.fd = fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		const int rc = poll(&pfd, 1, 200);

		if (rc == 0) {
			continue;
		}
		if (rc < 0) {
			if (sock_errno() == SOCK_EINTR) {
				continue;
			}
			return false;
		}

		const int n = (int) recv(fd, (char *) p + got, (int) (len - got), 0);

		if (n > 0) {
			got += (size_t) n;
			continue;
		}
		if (n == 0) {
			return false;	/* peer closed */
		}
		if (sock_errno() == SOCK_EWOULDBLOCK || sock_errno() == SOCK_EAGAIN ||
		    sock_errno() == SOCK_EINTR) {
			continue;
		}
		return false;
	}
	return true;
}

} /* namespace */

/* ----------------------------------------------------------------------
 * MachineIpcServer
 * -------------------------------------------------------------------- */

bool MachineIpcServer::Start(const std::string &endpoint,
                              std::function<void(const IpcRequest &)> on_request)
{
	if (running_.load()) {
		return false;
	}
	on_request_ = std::move(on_request);

#ifdef _WIN32
	(void) endpoint;
	const int fd = (int) socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return false;
	}
	struct sockaddr_in addr;
	std::memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;	/* OS-assigned; discovered below */
	if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) != 0 ||
	    listen(fd, 1) != 0) {
		closesocket(fd);
		return false;
	}
	socklen_t alen = sizeof(addr);
	getsockname(fd, (struct sockaddr *) &addr, &alen);
	bound_endpoint_ = "tcp:" + std::to_string((int) ntohs(addr.sin_port));
	socket_set_nonblocking(fd);
	listen_fd_ = fd;
#else
	struct sockaddr_un addr;
	if (endpoint.empty() || endpoint.size() >= sizeof(addr.sun_path)) {
		return false;
	}
	const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		return false;
	}
	std::memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	std::memcpy(addr.sun_path, endpoint.c_str(), endpoint.size());
	unlink(endpoint.c_str());	/* clear a stale socket from a killed previous run */
	if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) != 0) {
		close(fd);
		return false;
	}
	if (listen(fd, 1) != 0) {
		close(fd);
		unlink(endpoint.c_str());
		return false;
	}
	socket_set_nonblocking(fd);
	listen_fd_ = fd;
	sock_path_ = endpoint;
	bound_endpoint_ = endpoint;
#endif

	running_ = true;
	accept_thread_ = std::thread([this]() { AcceptLoop(); });
	return true;
}

void MachineIpcServer::AcceptLoop()
{
	while (running_.load()) {
		struct pollfd pfd;
		pfd.fd = listen_fd_;
		pfd.events = POLLIN;
		pfd.revents = 0;
		const int rc = poll(&pfd, 1, 200);

		if (rc <= 0) {
			continue;
		}
		const int cfd = (int) accept(listen_fd_, nullptr, nullptr);
		if (cfd < 0) {
			continue;
		}
#ifdef _WIN32
		socket_set_nodelay(cfd);	/* the other platforms use AF_UNIX */
#endif

		/* One client at a time - the Manager. A fresh connection (e.g. the
		   Manager restarting after a crash) replaces whatever was there,
		   since only one thing should be driving a machine's input. */
		{
			std::lock_guard<std::mutex> lock(client_mutex_);
			if (client_fd_ >= 0) {
				closesocket(client_fd_);
			}
			client_fd_ = cfd;
		}
		socket_set_nonblocking(cfd);
		ClientLoop(cfd);
	}
}

void MachineIpcServer::ClientLoop(int client_fd)
{
	IpcRequest req;

	while (running_.load()) {
		{
			std::lock_guard<std::mutex> lock(client_mutex_);
			if (client_fd_ != client_fd) {
				return;	/* superseded by a newer connection */
			}
		}
		if (!RecvExact(client_fd, &req, sizeof(req), &running_)) {
			break;
		}
		if (on_request_) {
			on_request_(req);
		}
	}

	std::lock_guard<std::mutex> lock(client_mutex_);
	if (client_fd_ == client_fd) {
		closesocket(client_fd_);
		client_fd_ = -1;
	}
}

void MachineIpcServer::SendEvent(const IpcEvent &event)
{
	std::lock_guard<std::mutex> lock(client_mutex_);
	if (client_fd_ < 0) {
		return;	/* nobody to tell; the framebuffer itself is unaffected */
	}
	if (!SendAll(client_fd_, &event, sizeof(event))) {
		closesocket(client_fd_);
		client_fd_ = -1;
	}
}

bool MachineIpcServer::HasClient() const
{
	std::lock_guard<std::mutex> lock(client_mutex_);

	return client_fd_ >= 0;
}

void MachineIpcServer::Stop()
{
	if (!running_.exchange(false)) {
		return;
	}
	if (accept_thread_.joinable()) {
		accept_thread_.join();
	}
	{
		std::lock_guard<std::mutex> lock(client_mutex_);
		if (client_fd_ >= 0) {
			closesocket(client_fd_);
			client_fd_ = -1;
		}
	}
	if (listen_fd_ >= 0) {
		closesocket(listen_fd_);
		listen_fd_ = -1;
	}
#ifndef _WIN32
	if (!sock_path_.empty()) {
		unlink(sock_path_.c_str());
	}
#endif
}

MachineIpcServer::~MachineIpcServer()
{
	Stop();
}

/* ----------------------------------------------------------------------
 * MachineIpcClient
 * -------------------------------------------------------------------- */

bool MachineIpcClient::Connect(const std::string &endpoint,
                                std::function<void(const IpcEvent &)> on_event)
{
	if (connected_.load()) {
		return false;
	}
	on_event_ = std::move(on_event);

#ifdef _WIN32
	if (endpoint.rfind("tcp:", 0) != 0) {
		return false;
	}
	const int port = std::atoi(endpoint.c_str() + 4);
	const int fd = (int) socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return false;
	}
	struct sockaddr_in addr;
	std::memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = htons((uint16_t) port);
	if (connect(fd, (struct sockaddr *) &addr, sizeof(addr)) != 0) {
		closesocket(fd);
		return false;
	}
	socket_set_nodelay(fd);
#else
	struct sockaddr_un addr;
	if (endpoint.empty() || endpoint.size() >= sizeof(addr.sun_path)) {
		return false;
	}
	const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0) {
		return false;
	}
	std::memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	std::memcpy(addr.sun_path, endpoint.c_str(), endpoint.size());
	if (connect(fd, (struct sockaddr *) &addr, sizeof(addr)) != 0) {
		close(fd);
		return false;
	}
#endif

	socket_set_nonblocking(fd);
	fd_ = fd;
	connected_ = true;
	read_thread_ = std::thread([this]() { ReadLoop(); });
	return true;
}

void MachineIpcClient::ReadLoop()
{
	IpcEvent ev;

	while (connected_.load()) {
		if (!RecvExact(fd_, &ev, sizeof(ev), &connected_)) {
			/* Losing the connection is the only notice that a machine the
			   Manager attached to, rather than started, has gone: there is no
			   process to watch and nothing sends an explicit Quit. Tested
			   again because Disconnect() clears it, and a disconnection this
			   end asked for is not news. */
			if (connected_.load() && on_event_) {
				IpcEvent gone{};

				gone.type = IpcEventType::Quit;
				on_event_(gone);
			}
			break;
		}
		if (on_event_) {
			on_event_(ev);
		}
	}
	connected_ = false;
}

void MachineIpcClient::Send(const IpcRequest &request)
{
	std::lock_guard<std::mutex> lock(send_mutex_);
	if (fd_ < 0) {
		return;
	}
	/* A send failure here is left for ReadLoop to notice (as a closed peer)
	   and unwind from, rather than torn down from two threads at once. */
	SendAll(fd_, &request, sizeof(request));
}

void MachineIpcClient::Disconnect()
{
	connected_ = false;
	if (fd_ >= 0) {
		/* Before the close, not instead of it: WSAPoll() does not report a
		   handle closed underneath it, so the reader stayed in poll() and the
		   join below waited for ever. */
		shutdown(fd_, SHUT_RDWR);
		closesocket(fd_);
	}
	if (read_thread_.joinable()) {
		read_thread_.join();
	}
	fd_ = -1;
}

MachineIpcClient::~MachineIpcClient()
{
	Disconnect();
}

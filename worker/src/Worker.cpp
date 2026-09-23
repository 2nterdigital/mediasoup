#define MS_CLASS "Worker"
// #define MS_LOG_DEV_LEVEL 3

#include "Worker.hpp"
#include "DepLibUV.hpp"
#include "Logger.hpp"
#include "MediaSoupErrors.hpp"
#include "Settings.hpp"
#include <FBS/response.h>
#include <uv.h>
#include <csignal> // SIGINT, SIGTERM
#include <vector>

/* Instance methods. */

Worker::Worker(Channel::ChannelSocket* channel, SharedInterface* shared)
  : channel(channel), shared(shared), signalHandle(std::make_unique<SignalHandle>(this))
{
	MS_TRACE();

	// Set us as Channel's listener.
	this->channel->SetListener(this);

	// Give the Channel the Shared instance.
	this->channel->SetShared(this->shared);

#ifdef MS_EXECUTABLE
	{
		// Add signals to handle.
		this->signalHandle->AddSignal(SIGINT, "INT");
		this->signalHandle->AddSignal(SIGTERM, "TERM");
	}
#endif

	// Tell the Node process that we are running.
	this->shared->GetChannelNotifier()->Emit(
	  std::to_string(Logger::Pid), FBS::Notification::Event::WORKER_RUNNING);

	MS_DEBUG_DEV("starting libuv loop");
	DepLibUV::RunLoop();
	MS_DEBUG_DEV("libuv loop ended");
}

Worker::~Worker()
{
	MS_TRACE();

	if (!this->closed)
	{
		Close();
	}
}

void Worker::Close()
{
	MS_TRACE();

	if (this->closed)
	{
		return;
	}

	this->closed = true;

	// Delete the SignalHandle.
	this->signalHandle.reset();

	// Delete all Routers.
	// NOTE: Must be done here, before deleting the WebRtcServers (which the
	// Routers may use) and before closing the Channel (since their destruction may
	// emit notifications).
	this->mapRouters.clear();

	// Delete all WebRtcServers.
	// NOTE: Must be done here, before closing the Channel.
	this->mapWebRtcServers.clear();

	// Close the Channel.
	this->channel->Close();
}

flatbuffers::Offset<FBS::Worker::DumpResponse> Worker::FillBuffer(
  flatbuffers::FlatBufferBuilder& builder) const
{
	MS_TRACE();

	// Add webRtcServerIds.
	std::vector<flatbuffers::Offset<flatbuffers::String>> webRtcServerIds;

	webRtcServerIds.reserve(this->mapWebRtcServers.size());

	for (const auto& kv : this->mapWebRtcServers)
	{
		const auto& webRtcServerId = kv.first;

		webRtcServerIds.push_back(builder.CreateString(webRtcServerId));
	}

	// Add routerIds.
	std::vector<flatbuffers::Offset<flatbuffers::String>> routerIds;

	routerIds.reserve(this->mapRouters.size());

	for (const auto& kv : this->mapRouters)
	{
		const auto& routerId = kv.first;

		routerIds.push_back(builder.CreateString(routerId));
	}

	// Add channelMessageHandlers.
	const flatbuffers::Offset<FBS::Worker::ChannelMessageHandlers> channelMessageHandlers =
	  this->shared->GetChannelMessageRegistrator()->FillBuffer(builder);

	return FBS::Worker::CreateDumpResponseDirect(
	  builder,
	  Logger::Pid,
	  std::addressof(webRtcServerIds),
	  std::addressof(routerIds),
	  channelMessageHandlers);
}

flatbuffers::Offset<FBS::Worker::ResourceUsageResponse> Worker::FillBufferResourceUsage(
  flatbuffers::FlatBufferBuilder& builder) const
{
	MS_TRACE();

	// uv_getrusage() (used here through mediasoup 0.27-0.28) reports whole-*process* usage:
	// uv_getrusage(3) wraps getrusage(RUSAGE_SELF, ...) on POSIX and
	// GetProcessTimes()/GetProcessMemoryInfo() on Windows. The Rust binding runs every Worker as a
	// thread inside one process, so every worker's ResourceUsageResponse carried the identical
	// ru_utime/ru_stime/ru_maxrss (ech0-media issue #130: every `worker` Prometheus label read the
	// same process-wide number).
	//
	// This request is handled on the calling worker's own libuv loop thread: Worker::HandleRequest()
	// above runs as Channel::ChannelSocket::Listener's callback, itself driven by this worker's own
	// DepLibUV::RunLoop() (see Worker::Run() above) - never on another worker's thread or a shared
	// pool. uv_getrusage_thread() (libuv >= 1.50; this fork bundles 1.51.0 -
	// worker/subprojects/libuv.wrap) therefore reports exactly this worker's own CPU time.
	uv_rusage_t uvThreadRusage{}; // NOLINT(cppcoreguidelines-pro-type-member-init)
	int err = uv_getrusage_thread(std::addressof(uvThreadRusage));

	if (err == UV_ENOTSUP)
	{
		// No per-thread rusage on this platform: libuv returns UV_ENOTSUP when it has neither the
		// macOS mach_thread_self() path nor RUSAGE_LWP/RUSAGE_THREAD (libuv src/unix/core.c,
		// uv_getrusage_thread()). Fall back to the previous, process-wide reading instead of failing
		// the request - every worker duplicating the same process-wide number is exactly what this
		// bug already shipped as, so this keeps that platform's `/metrics` working unchanged rather
		// than newly breaking it.
		err = uv_getrusage(std::addressof(uvThreadRusage));
	}

	if (err != 0)
	{
		MS_THROW_ERROR("uv_getrusage_thread() failed: %s", uv_strerror(err));
	}

	// ru_maxrss is deliberately re-read from the process-wide uv_getrusage() below instead of taken
	// from uvThreadRusage above: uv_getrusage_thread() does not give it a meaningful per-thread value
	// on any platform this fork builds for. Linux and the BSDs (getrusage(RUSAGE_THREAD/RUSAGE_LWP,
	// ...)) still report the *process's* resident set, because every thread of a process shares one
	// address space (one `mm_struct` on Linux) - there is no such thing as "this thread's RSS"
	// there. macOS (mach thread_info) and Windows (GetThreadTimes()) do not fill ru_maxrss through
	// the per-thread call at all; libuv zeroes it there instead (its own uv_getrusage_thread() doc:
	// "On macOS and Windows not all fields are set, the unsupported fields are filled with zeroes").
	// Reporting the process-wide max_rss for every worker is the honest number (peak RSS of the
	// process those workers' threads share), not a second, silently-zeroed per-worker bug hiding
	// behind the CPU fix.
	uv_rusage_t uvProcessRusage{}; // NOLINT(cppcoreguidelines-pro-type-member-init)
	err = uv_getrusage(std::addressof(uvProcessRusage));

	if (err != 0)
	{
		MS_THROW_ERROR("uv_getrusage() failed: %s", uv_strerror(err));
	}

	return FBS::Worker::CreateResourceUsageResponse(
	  builder,
	  // Add ru_utime (uv_timeval_t, user CPU time used, converted to ms) - this worker thread's own
	  // (uv_getrusage_thread(); see the comment above).
	  (uvThreadRusage.ru_utime.tv_sec * static_cast<uint64_t>(1000)) + (uvThreadRusage.ru_utime.tv_usec / 1000),
	  // Add ru_stime (uv_timeval_t, system CPU time used, converted to ms) - likewise per-thread.
	  (uvThreadRusage.ru_stime.tv_sec * static_cast<uint64_t>(1000)) + (uvThreadRusage.ru_stime.tv_usec / 1000),
	  // Add ru_maxrss (uint64_t, maximum resident set size, in kilobytes - getrusage(2)'s native
	  // unit, which libuv normalizes every platform to) - the process's, not this thread's; see the
	  // comment above for why.
	  uvProcessRusage.ru_maxrss,

	  // Add ru_ixrss (uint64_t, integral shared memory size).
	  uvThreadRusage.ru_ixrss,

	  // Add ru_idrss (uint64_t, integral unshared data size).
	  uvThreadRusage.ru_idrss,

	  // Add ru_isrss (uint64_t, integral unshared stack size).
	  uvThreadRusage.ru_isrss,

	  // Add ru_minflt (uint64_t, page reclaims, soft page faults).
	  uvThreadRusage.ru_minflt,

	  // Add ru_majflt (uint64_t, page faults, hard page faults).
	  uvThreadRusage.ru_majflt,

	  // Add ru_nswap (uint64_t, swaps).
	  uvThreadRusage.ru_nswap,

	  // Add ru_inblock (uint64_t, block input operations).
	  uvThreadRusage.ru_inblock,

	  // Add ru_oublock (uint64_t, block output operations).
	  uvThreadRusage.ru_oublock,

	  // Add ru_msgsnd (uint64_t, IPC messages sent).
	  uvThreadRusage.ru_msgsnd,

	  // Add ru_msgrcv (uint64_t, IPC messages received).
	  uvThreadRusage.ru_msgrcv,

	  // Add ru_nsignals (uint64_t, signals received).
	  uvThreadRusage.ru_nsignals,
	  // Add ru_nvcsw (uint64_t, voluntary context switches).
	  uvThreadRusage.ru_nvcsw,
	  // Add ru_nivcsw (uint64_t, involuntary context switches).
	  uvThreadRusage.ru_nivcsw);
}

RTC::WebRtcServer* Worker::AssertAndGetWebRtcServerById(
  const std::string& webRtcServerId, const std::string& method) const
{
	MS_TRACE();

	const auto it = this->mapWebRtcServers.find(webRtcServerId);

	if (it == this->mapWebRtcServers.end())
	{
		MS_THROW_NOT_FOUND_ERROR("WebRtcServer not found [method:%s]", method.c_str());
	}

	const auto& webRtcServer = it->second;

	return webRtcServer.get();
}

RTC::Router* Worker::AssertAndGetRouterById(const std::string& routerId, const std::string& method) const
{
	MS_TRACE();

	const auto it = this->mapRouters.find(routerId);

	if (it == this->mapRouters.end())
	{
		MS_THROW_NOT_FOUND_ERROR("Router not found [method:%s]", method.c_str());
	}

	const auto& router = it->second;

	return router.get();
}

void Worker::CheckNoWebRtcServer(const std::string& webRtcServerId, const std::string& method) const
{
	MS_TRACE();

	if (this->mapWebRtcServers.contains(webRtcServerId))
	{
		MS_THROW_ERROR(
		  "a WebRtcServer with same webRtcServerId already exists [method:%s]", method.c_str());
	}
}

void Worker::CheckNoRouter(const std::string& routerId, const std::string& method) const
{
	MS_TRACE();

	if (this->mapRouters.contains(routerId))
	{
		MS_THROW_ERROR("a Router with same routerId already exists [method:%s]", method.c_str());
	}
}

void Worker::HandleRequest(Channel::ChannelRequest* request)
{
	MS_TRACE();

	MS_DEBUG_DEV(
	  "Channel request received [method:%s, id:%" PRIu32 "]", request->methodCStr, request->id);

	switch (request->method)
	{
		case Channel::ChannelRequest::Method::WORKER_DUMP:
		{
			const auto dumpOffset = FillBuffer(request->GetBufferBuilder());

			request->Accept(FBS::Response::Body::Worker_DumpResponse, dumpOffset);

			break;
		}

		case Channel::ChannelRequest::Method::WORKER_GET_RESOURCE_USAGE:
		{
			const auto resourceUsageOffset = FillBufferResourceUsage(request->GetBufferBuilder());

			request->Accept(FBS::Response::Body::Worker_ResourceUsageResponse, resourceUsageOffset);

			break;
		}

		case Channel::ChannelRequest::Method::WORKER_UPDATE_SETTINGS:
		{
			Settings::HandleRequest(request);

			break;
		}

		case Channel::ChannelRequest::Method::WORKER_CREATE_WEBRTCSERVER:
		{
			const auto* const body    = request->data->body_as<FBS::Worker::CreateWebRtcServerRequest>();
			const auto webRtcServerId = body->webRtcServerId()->str();

			CheckNoWebRtcServer(webRtcServerId, request->methodCStr);

			this->mapWebRtcServers[webRtcServerId] =
			  std::make_unique<RTC::WebRtcServer>(this->shared, webRtcServerId, body->listenInfos());

			MS_DEBUG_DEV("WebRtcServer created [webRtcServerId:%s]", webRtcServerId.c_str());

			request->Accept();

			break;
		}

		case Channel::ChannelRequest::Method::WORKER_WEBRTCSERVER_CLOSE:
		{
			const auto* const body    = request->data->body_as<FBS::Worker::CloseWebRtcServerRequest>();
			const auto webRtcServerId = body->webRtcServerId()->str();
			const auto* const webRtcServer =
			  AssertAndGetWebRtcServerById(webRtcServerId, request->methodCStr);

			// Remove it from the map. The extracted entry also keeps the WebRtcServer
			// alive, so `webRtcServer` remains valid below, and deletes it when leaving
			// this block.
			const auto extractedWebRtcServer = this->mapWebRtcServers.extract(webRtcServer->id);

			MS_DEBUG_DEV("WebRtcServer closed [id:%s]", webRtcServer->id.c_str());

			request->Accept();

			break;
		}

		case Channel::ChannelRequest::Method::WORKER_CREATE_ROUTER:
		{
			const auto* const body = request->data->body_as<FBS::Worker::CreateRouterRequest>();
			const auto routerId    = body->routerId()->str();

			CheckNoRouter(routerId, request->methodCStr);

			this->mapRouters[routerId] = std::make_unique<RTC::Router>(this->shared, routerId, this);

			MS_DEBUG_DEV("Router created [routerId:%s]", routerId.c_str());

			request->Accept();

			break;
		}

		case Channel::ChannelRequest::Method::WORKER_CLOSE_ROUTER:
		{
			const auto* const body   = request->data->body_as<FBS::Worker::CloseRouterRequest>();
			const auto routerId      = body->routerId()->str();
			const auto* const router = AssertAndGetRouterById(routerId, request->methodCStr);

			// Remove it from the map. The extracted entry also keeps the Router alive,
			// so `router` remains valid below, and deletes it when leaving this block.
			const auto extractedRouter = this->mapRouters.extract(router->id);

			MS_DEBUG_DEV("Router closed [id:%s]", router->id.c_str());

			request->Accept();

			break;
		}

		// Any other request must be delivered to the corresponding Router.
		default:
		{
			auto* const handler =
			  this->shared->GetChannelMessageRegistrator()->GetChannelRequestHandler(request->handlerId);

			if (!handler)
			{
				MS_THROW_NOT_FOUND_ERROR(
				  "Channel request handler with ID %s not found [method:%s]",
				  request->handlerId.c_str(),
				  request->methodCStr);
			}

			handler->HandleRequest(request);

			break;
		}
	}
}

void Worker::HandleNotification(Channel::ChannelNotification* notification)
{
	MS_TRACE();

	MS_DEBUG_DEV("Channel notification received [event:%s]", notification->eventCStr);

	// NOTE: We want a switch here, as in every other notification handler.
	// NOLINTNEXTLINE(readability-trivial-switch)
	switch (notification->data->event())
	{
		case Channel::ChannelNotification::Event::WORKER_CLOSE:
		{
			if (this->closed)
			{
				return;
			}

			MS_DEBUG_DEV("closing Worker");

			Close();

			break;
		}

		default:
		{
			auto* const handler =
			  this->shared->GetChannelMessageRegistrator()->GetChannelNotificationHandler(
			    notification->handlerId);

			if (handler == nullptr)
			{
				MS_THROW_NOT_FOUND_ERROR(
				  "Channel notification handler with ID %s not found", notification->handlerId.c_str());
			}

			handler->HandleNotification(notification);
		}
	}
}

void Worker::OnChannelClosed(Channel::ChannelSocket* /*socket*/)
{
	MS_TRACE_STD();

	// Only needed for executable, library user can close channel earlier and it
	// is fine.
#ifdef MS_EXECUTABLE
	// If the pipe is remotely closed it may mean that mediasoup Node process
	// abruptly died (SIGKILL?) so we must die.
	MS_ERROR_STD("channel remotely closed, closing myself");
#endif

	Close();
}

void Worker::OnSignal(SignalHandle* /*signalHandle*/, int signum)
{
	MS_TRACE();

	if (this->closed)
	{
		return;
	}

	switch (signum)
	{
		case SIGINT:
		case SIGTERM:
		{
			MS_DEBUG_DEV("%s signal received, closing myself", signum == SIGINT ? "INT" : "TERM");

			Close();

			break;
		}

		default:
		{
			MS_WARN_DEV("ignoring received non handled signal [signum:%d]", signum);
		}
	}
}

RTC::WebRtcServer* Worker::OnRouterNeedWebRtcServer(
  RTC::Router* /*router*/, const std::string& webRtcServerId)
{
	MS_TRACE();

	const auto it = this->mapWebRtcServers.find(webRtcServerId);

	if (it == this->mapWebRtcServers.end())
	{
		return nullptr;
	}

	const auto& webRtcServer = it->second;

	return webRtcServer.get();
}

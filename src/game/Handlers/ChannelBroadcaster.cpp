#include <thread>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include "ChannelBroadcaster.h"
#include "ChannelMgr.h"
#include "World.h"


ChannelBroadcaster::ChannelBroadcaster() : MessageQueue(15)
{
	StartThread();
}

ChannelBroadcaster::~ChannelBroadcaster()
{
	Stop();
}

void ChannelBroadcaster::StartThread()
{
	Worker = new std::thread([this]()
	{
		ThreadProc();
	});
}

void ChannelBroadcaster::Stop()
{
	if (Worker == nullptr)
	{
		return;
	}
	
	if (Worker->joinable())
	{
		Worker->join();
	}

	delete Worker;
	Worker = nullptr;
}

namespace
{
	// Wakes the worker out of its idle wait.
	//
	// EnableSendingMessages is called by the world thread at the start of every map update and
	// waits until the worker has picked the flag up. The worker used to idle in sleep_for(1 ms),
	// and on Windows a sleep ends on the next timer tick (15.6 ms apart by default), so the
	// world thread stood still for 9 ms of every tick (measured 2026-12-14 with 1000 bots:
	// 9.3 ms of a 67 ms tick). With the signal the worker answers within the time of a thread
	// switch.
	//
	// Never destroyed: the worker may still be in its wait while statics are torn down.
	struct WorkerWakeUp
	{
		std::mutex mutex;
		std::condition_variable signal;
	};

	WorkerWakeUp& GetWorkerWakeUp()
	{
		static WorkerWakeUp* wakeUp = new WorkerWakeUp;
		return *wakeUp;
	}
}

void ChannelBroadcaster::EnableSendingMessages()
{
	{
		// Under the mutex, so the worker cannot miss it between testing the flag and waiting.
		std::lock_guard<std::mutex> lock(GetWorkerWakeUp().mutex);
		bShouldSentMessages.store(true);
	}
	GetWorkerWakeUp().signal.notify_one();
	while (!bIsWorking.load() && !sWorld.IsStopped())
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(0));
	}
}

void ChannelBroadcaster::DisableSendingMessages()
{
	{
		// Under the mutex and signalled, so a worker idling in its empty-queue wait leaves it at once.
		std::lock_guard<std::mutex> lock(GetWorkerWakeUp().mutex);
		bShouldSentMessages.store(false);
	}
	GetWorkerWakeUp().signal.notify_one();
	while (bIsWorking.load())
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(0));
	}
}

// MessageQueue is a single-producer, single-consumer queue (moodycamel::ReaderWriterQueue): the worker thread is
// the one consumer, but Channel::AsyncSay enqueues from every thread that handles a channel message (the world
// thread, map threads, the bot module's turns). The producers take this lock so the queue sees one at a time.
static std::mutex& EnqueueLock()
{
	static std::mutex lock;
	return lock;
}

void ChannelBroadcaster::EnqueueMessage(std::string&& Message, const std::string& ChannelName, ObjectGuid PlayerGuid, uint32 Language, Team ChannelTeam, bool bSkipChecks)
{
	ChannelMessage msg{std::move(Message), ChannelName, PlayerGuid, Language, ChannelTeam, bSkipChecks };
	{
		std::lock_guard<std::mutex> guard(EnqueueLock());
		MessageQueue.enqueue(std::move(msg));
	}
	// Wake the worker if it idles on an empty queue. Taking the wake-up mutex first means the worker is
	// either before its emptiness test (and sees this message) or already waiting (and gets the signal).
	{
		std::lock_guard<std::mutex> lock(GetWorkerWakeUp().mutex);
	}
	GetWorkerWakeUp().signal.notify_one();
}

void ChannelBroadcaster::ThreadProc()
{
	while (!sWorld.IsStopped())
	{
		while (bShouldSentMessages.load() && !sWorld.IsStopped())
		{
			bIsWorking.store(true);


			constexpr int32 MessageLimit = 5;
			int32 MessageIterator = 0;


			ChannelMessage msg;
			while (MessageIterator < 5 && MessageQueue.try_dequeue(msg))
			{
				ChannelMessage& ChanMsg = msg;

				ChannelMgr* ChannelManager = channelMgr(ChanMsg.ChannelTeam);
				Channel* TargetChannel = ChannelManager->GetOrCreateChannel(ChanMsg.ChannelName);
				TargetChannel->Say(ChanMsg.PlayerGuid, ChanMsg.Message.c_str(), ChanMsg.Language, ChanMsg.bSkipChecks);
				MessageIterator++;
			}

			// An empty queue used to spin this loop for the whole map update (a full core). Wait for
			// EnqueueMessage or DisableSendingMessages to signal instead; the timeout is only a backstop.
			if (MessageIterator == 0)
			{
				std::unique_lock<std::mutex> lock(GetWorkerWakeUp().mutex);
				GetWorkerWakeUp().signal.wait_for(lock, std::chrono::milliseconds(5), [this]()
				{
					return MessageQueue.peek() != nullptr || !bShouldSentMessages.load() || sWorld.IsStopped();
				});
			}
		}
		bIsWorking.store(false);

		// Idle until EnableSendingMessages signals; the timeout keeps the shutdown test of the
		// outer loop running.
		std::unique_lock<std::mutex> lock(GetWorkerWakeUp().mutex);
		GetWorkerWakeUp().signal.wait_for(lock, std::chrono::milliseconds(1), [this]()
		{
			return bShouldSentMessages.load() || sWorld.IsStopped();
		});
	}
}

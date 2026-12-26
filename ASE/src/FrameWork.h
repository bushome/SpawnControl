#pragma once

// Helpers for work that must not hold up a server frame. No game or server API types, so both are covered
// by the stand-alone tests, and the file is the same in ..\ASA and ..\ASE.
//
//   FrameShare      splits a "so many per second" setting over the frames
//   BackgroundTask  runs one calculation on its own thread and hands the result back to the game thread

#include <algorithm>
#include <atomic>
#include <exception>
#include <memory>
#include <system_error>
#include <thread>
#include <utility>

namespace SpawnControl
{
	// How many items this frame may handle so that a second's worth of frames adds up to the rate. Fractions
	// carry over (10 a second at 30 frames is one every third frame). After a long frame it does not catch
	// up: a server that falls below 10 frames a second gets less of this work, not more.
	class FrameShare
	{
	public:
		int Take(int per_second, double frame_seconds)
		{
			constexpr double kLongestFrame = 0.1;
			if (per_second <= 0 || !(frame_seconds > 0))
				return 0;
			carry_ += per_second * (std::min)(frame_seconds, kLongestFrame);
			const int whole = static_cast<int>(carry_);
			carry_ -= whole;
			return whole;
		}

	private:
		double carry_ = 0;
	};

	// One calculation at a time. Start, Take and Cancel are for the game thread; the work gets everything it
	// needs by value and must not touch game objects.
	template <class Result>
	class BackgroundTask
	{
	public:
		BackgroundTask() = default;
		BackgroundTask(const BackgroundTask&) = delete;
		BackgroundTask& operator=(const BackgroundTask&) = delete;
		~BackgroundTask() { Cancel(); }

		// Drops an earlier task that was never taken. If no thread can be made, the work runs right here.
		template <class Work>
		void Start(Work work)
		{
			Cancel();
			auto state = std::make_shared<State>();
			auto shared_work = std::make_shared<Work>(std::move(work));
			const auto run = [state, shared_work]() mutable noexcept
			{
				try
				{
					state->result = std::make_unique<Result>((*shared_work)());
				}
				catch (...)
				{
					state->error = std::current_exception();
				}
				shared_work.reset(); // what it held is freed here, not on the game thread
				state->done.store(true, std::memory_order_release);
			};
			state_ = state;
			shared_work.reset();
			try
			{
				thread_ = std::jthread(run);
			}
			catch (const std::system_error&)
			{
				auto here = run;
				here();
			}
		}

		bool Running() const { return state_ != nullptr; }

		// The result once it is there, null until then. Throws what the work threw. Either way the task is
		// over then and another can be started.
		std::unique_ptr<Result> Take()
		{
			if (!state_ || !state_->done.load(std::memory_order_acquire))
				return nullptr;
			const std::shared_ptr<State> state = std::move(state_);
			state_.reset();
			if (thread_.joinable())
				thread_.join();
			if (state->error)
				std::rethrow_exception(state->error);
			return std::move(state->result);
		}

		// Waits for the thread and drops its result.
		void Cancel() noexcept
		{
			if (thread_.joinable())
				thread_.join();
			state_.reset();
		}

	private:
		struct State
		{
			std::unique_ptr<Result> result;
			std::exception_ptr error;
			std::atomic<bool> done{ false };
		};
		std::shared_ptr<State> state_;
		std::jthread thread_;
	};
} // namespace SpawnControl

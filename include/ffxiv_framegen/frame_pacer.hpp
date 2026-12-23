#pragma once

// Pure timing logic for the overlay presenter. No Windows dependency, so it is
// covered by tests/pure_logic_tests.cpp on any host.

#include <algorithm>

namespace ffxiv_framegen
{
	struct PacePlan
	{
		double generated_at = 0.0; // seconds; only meaningful with a generated frame
		double real_at = 0.0;
	};

	// Decides when the generated and the real frame are shown. All times are
	// seconds on one monotonic clock.
	//
	// The generated frame sits halfway between the previous and the current real
	// frame, so the current real frame has to be held back by half an interval.
	// That half interval is the whole intentional delay: `real_at` never exceeds
	// ready + kMaxHold intervals, so an overestimated interval cannot build up a
	// backlog.
	class FramePacer
	{
	public:
		static constexpr double kMinInterval = 1.0 / 500.0;
		static constexpr double kMaxInterval = 1.0 / 10.0;
		static constexpr double kMaxHold = 0.75;

		void reset()
		{
			have_ready_ = false;
			have_real_ = false;
			interval_ = 0.0;
		}

		// `ready`: the moment the frame's GPU work was observed complete.
		PacePlan plan(double ready, bool has_generated)
		{
			if (have_ready_)
			{
				const double measured = ready - last_ready_;
				if (measured > kMaxInterval)
				{
					// Loading screen, alt-tab or a long hitch: not a cadence.
					interval_ = 0.0;
					have_real_ = false;
				}
				else if (measured > 0.0)
				{
					const double sample = std::max(measured, kMinInterval);
					interval_ = interval_ <= 0.0 ? sample : interval_ + (sample - interval_) * kSmoothing;
				}
			}
			have_ready_ = true;
			last_ready_ = ready;

			PacePlan result;
			result.generated_at = ready;
			result.real_at = ready;
			if (has_generated && interval_ > 0.0)
			{
				const double half = interval_ * 0.5;
				if (have_real_)
					result.generated_at = std::clamp(
						last_real_ + half, ready, ready + interval_ * (kMaxHold - 0.5));
				result.real_at = result.generated_at + half;
			}
			last_real_ = result.real_at;
			have_real_ = true;
			return result;
		}

		double interval() const { return interval_; }

	private:
		static constexpr double kSmoothing = 0.15;
		bool have_ready_ = false;
		bool have_real_ = false;
		double last_ready_ = 0.0;
		double last_real_ = 0.0;
		double interval_ = 0.0;
	};
}

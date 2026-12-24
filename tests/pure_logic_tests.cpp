// Platform-independent tests: c++ -std=c++20 -Iinclude tests/pure_logic_tests.cpp
#include "ffxiv_framegen/frame_math.hpp"
#include "ffxiv_framegen/frame_pacer.hpp"
#include "ffxiv_framegen/model_staging.hpp"

#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

using namespace ffxiv_framegen;

namespace
{
	int failures = 0;
	void check(bool ok, const char *what)
	{
		std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
		failures += ok ? 0 : 1;
	}

	struct Pacing
	{
		double worst_gap_error = 0; // relative to the ideal half interval
		double worst_hold = 0;      // real frame delay in intervals
		bool ordered = true;
	};

	Pacing simulate(double interval, double jitter, int frames, double drift = 0.0)
	{
		std::mt19937 rng(7);
		std::uniform_real_distribution<double> noise(-jitter, jitter);
		FramePacer pacer;
		Pacing out;
		double clock = 1.0, previous_shown = 0;
		for (int i = 0; i < frames; ++i)
		{
			clock += interval * (1.0 + drift * i / frames);
			const double ready = clock + noise(rng) * interval;
			const bool generated = i > 0;
			const PacePlan plan = pacer.plan(ready, generated);
			if (plan.generated_at < ready - 1e-12 || plan.real_at < plan.generated_at)
				out.ordered = false;
			if (i > 60)
			{
				const double half = interval * (1.0 + drift * i / frames) * 0.5;
				out.worst_gap_error = std::max(out.worst_gap_error,
					std::fabs((plan.generated_at - previous_shown) / half - 1.0));
				out.worst_gap_error = std::max(out.worst_gap_error,
					std::fabs((plan.real_at - plan.generated_at) / half - 1.0));
				out.worst_hold = std::max(out.worst_hold, (plan.real_at - ready) / (half * 2));
			}
			if (i > 0 && plan.generated_at < previous_shown - 1e-12 && jitter == 0.0)
				out.ordered = false;
			previous_shown = plan.real_at;
		}
		return out;
	}

	void test_pacer()
	{
		const Pacing steady = simulate(1.0 / 60, 0.0, 2000);
		check(steady.ordered, "pacer: frames ordered at steady 60 fps");
		check(steady.worst_gap_error < 0.01, "pacer: even spacing at steady 60 fps");
		check(steady.worst_hold < 0.51, "pacer: real frame held only half an interval");

		const Pacing noisy = simulate(1.0 / 60, 0.08, 20000);
		check(noisy.ordered, "pacer: generated never precedes its GPU work, real never precedes generated");
		check(noisy.worst_hold <= FramePacer::kMaxHold * 1.15, "pacer: latency bounded under jitter");

		// Speeding up from 30 to 60 fps overestimates the interval the whole way.
		const Pacing faster = simulate(1.0 / 30, 0.0, 600, -0.5);
		check(faster.worst_hold <= FramePacer::kMaxHold * 1.05, "pacer: no backlog while fps rises");

		FramePacer pacer;
		double t = 0;
		for (int i = 0; i < 100; ++i)
			pacer.plan(t += 1.0 / 60, i > 0);
		const PacePlan after_hitch = pacer.plan(t += 3.0, true);
		check(after_hitch.real_at == t, "pacer: a 3 s hitch adds no delay");
		check(pacer.interval() == 0.0, "pacer: a hitch is not learned as a cadence");
		const PacePlan plain = pacer.plan(t += 1.0 / 60, false);
		check(plain.real_at == t, "pacer: a frame without a generated one is shown at once");
	}

	void rotation_view(double yaw, const double (&eye)[3], float (&out)[16])
	{
		const double c = std::cos(yaw), s = std::sin(yaw);
		const double r[3][3] = {{c, 0, s}, {0, 1, 0}, {-s, 0, c}}; // rows: world axes in view
		for (int i = 0; i < 16; ++i)
			out[i] = i % 5 == 0 ? 1.0f : 0.0f;
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				out[i * 4 + j] = static_cast<float>(r[i][j]);
		for (int j = 0; j < 3; ++j)
			out[12 + j] = static_cast<float>(-(eye[0] * r[0][j] + eye[1] * r[1][j] + eye[2] * r[2][j]));
	}

	void transform(const double (&v)[4], const Mat4 &m, double (&out)[4])
	{
		for (int c = 0; c < 4; ++c)
			out[c] = v[0] * m[c] + v[1] * m[4 + c] + v[2] * m[8 + c] + v[3] * m[12 + c];
	}

	void test_camera()
	{
		// Reversed-Z infinite right-handed projection, as FFXIV uses.
		const float projection[16] = {1.2f, 0, 0, 0, 0, 2.1f, 0, 0, 0, 0, 0, -1, 0, 0, 0.1f, 0};
		const double eye_a[3] = {100, 20, -40}, eye_b[3] = {100.3, 20.1, -39.5};
		float view_a[16], view_b[16];
		rotation_view(0.40, eye_a, view_a);
		rotation_view(0.42, eye_b, view_b);

		CameraHistory history;
		CameraConstants first, second;
		check(history.advance(view_a, projection, true, first), "camera: first frame accepted");
		check(std::fabs(first.clip_to_prev[0][0] - 1) < 1e-6 && std::fabs(first.clip_to_prev[3][0]) < 1e-6,
		      "camera: reset gives identity reprojection");
		check(history.advance(view_b, projection, false, second), "camera: second frame accepted");

		const double world[4] = {95, 22, -70, 1};
		double clip_a[4], clip_b[4], reprojected[4], back[4];
		transform(world, mat4_mul(mat4_from(view_a), mat4_from(projection)), clip_a);
		transform(world, mat4_mul(mat4_from(view_b), mat4_from(projection)), clip_b);
		transform(clip_b, mat4_from(&second.clip_to_prev[0][0]), reprojected);
		transform(clip_a, mat4_from(&second.prev_to_clip[0][0]), back);
		bool forward_ok = true, back_ok = true;
		for (int i = 0; i < 3; ++i)
		{
			forward_ok &= std::fabs(reprojected[i] / reprojected[3] - clip_a[i] / clip_a[3]) < 1e-3;
			back_ok &= std::fabs(back[i] / back[3] - clip_b[i] / clip_b[3]) < 1e-3;
		}
		check(forward_ok, "camera: clip_to_prev lands on the previous frame's position");
		check(back_ok, "camera: prev_to_clip lands on the current frame's position");
		check(std::fabs(second.position[0] - eye_b[0]) < 1e-3 && std::fabs(second.position[2] - eye_b[2]) < 1e-3,
		      "camera: world position recovered from the view matrix");

		// A point ahead of the camera must have positive w and lie along `forward`.
		double ahead[4] = {eye_b[0] + second.forward[0] * 5, eye_b[1] + second.forward[1] * 5,
		                   eye_b[2] + second.forward[2] * 5, 1}, clip[4];
		transform(ahead, mat4_mul(mat4_from(view_b), mat4_from(projection)), clip);
		check(clip[3] > 4.9 && std::fabs(clip[0]) < 1e-3, "camera: forward vector points into the screen");

		const float zero[16]{};
		check(!history.advance(zero, projection, false, second) && !history.valid(),
		      "camera: singular matrix rejected and history dropped");
	}

	void test_model_staging()
	{
		const ModelFile game{"310.2.1.0", 100};
		check(!staged_model_outdated(game, game), "staging: identical copy kept");
		check(staged_model_outdated(game, {"310.2.0.0", 100}), "staging: older copy replaced");
		check(staged_model_outdated({"310.10.0.0", 100}, {"310.9.0.0", 100}),
		      "staging: versions compared as numbers");
		check(!staged_model_outdated(game, {"310.3.0.0", 90}), "staging: newer copy kept");
		check(staged_model_outdated(game, {"310.2.1.0", 40}), "staging: truncated copy replaced");
		check(staged_model_outdated(game, {"unreadable", 40}), "staging: unreadable copy replaced");
	}
}

int main()
{
	test_pacer();
	test_camera();
	test_model_staging();
	std::printf("%d failure(s)\n", failures);
	return failures == 0 ? 0 : 1;
}

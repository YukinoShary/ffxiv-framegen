#pragma once

// Camera math for DLSS-G: row-major matrices, row vectors (v * M), the same
// convention NVIDIA's DLSS-FG guide and the game's Render.Camera use. Computed
// in double because clip-to-previous-clip is the product of a near-singular
// inverse and an almost identical matrix.

#include <array>
#include <cmath>
#include <utility>

namespace ffxiv_framegen
{
	using Mat4 = std::array<double, 16>;

	inline Mat4 mat4_identity()
	{
		return {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
	}

	inline Mat4 mat4_from(const float *m)
	{
		Mat4 out{};
		for (int i = 0; i < 16; ++i)
			out[i] = m[i];
		return out;
	}

	inline void mat4_store(const Mat4 &m, float (&out)[4][4])
	{
		for (int i = 0; i < 16; ++i)
			out[i / 4][i % 4] = static_cast<float>(m[i]);
	}

	inline Mat4 mat4_mul(const Mat4 &a, const Mat4 &b)
	{
		Mat4 out{};
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c)
				for (int k = 0; k < 4; ++k)
					out[r * 4 + c] += a[r * 4 + k] * b[k * 4 + c];
		return out;
	}

	// Gauss-Jordan with partial pivoting. Returns false for singular/non-finite input.
	inline bool mat4_inverse(const Mat4 &input, Mat4 &out)
	{
		Mat4 a = input;
		out = mat4_identity();
		for (int col = 0; col < 4; ++col)
		{
			int pivot = col;
			for (int r = col + 1; r < 4; ++r)
				if (std::fabs(a[r * 4 + col]) > std::fabs(a[pivot * 4 + col]))
					pivot = r;
			const double p = a[pivot * 4 + col];
			if (!std::isfinite(p) || std::fabs(p) < 1e-30)
				return false;
			for (int c = 0; c < 4; ++c)
			{
				std::swap(a[pivot * 4 + c], a[col * 4 + c]);
				std::swap(out[pivot * 4 + c], out[col * 4 + c]);
			}
			for (int c = 0; c < 4; ++c)
			{
				a[col * 4 + c] /= p;
				out[col * 4 + c] /= p;
			}
			for (int r = 0; r < 4; ++r)
			{
				if (r == col)
					continue;
				const double f = a[r * 4 + col];
				for (int c = 0; c < 4; ++c)
				{
					a[r * 4 + c] -= f * a[col * 4 + c];
					out[r * 4 + c] -= f * out[col * 4 + c];
				}
			}
		}
		for (const double v : out)
			if (!std::isfinite(v))
				return false;
		return true;
	}

	struct CameraConstants
	{
		float view_to_clip[4][4]{};
		float clip_to_view[4][4]{};
		float clip_to_prev[4][4]{};
		float prev_to_clip[4][4]{};
		float position[3]{};
		float right[3]{};
		float up[3]{};
		float forward[3]{};
	};

	// Keeps the previous frame's view-projection. `reset` must be true whenever
	// the previous call was not for the directly preceding rendered frame.
	class CameraHistory
	{
	public:
		void clear() { valid_ = false; }
		bool valid() const { return valid_; }

		bool advance(const float *view, const float *projection, bool reset, CameraConstants &out)
		{
			const Mat4 v = mat4_from(view);
			const Mat4 p = mat4_from(projection);
			const Mat4 vp = mat4_mul(v, p);
			Mat4 inverse_view, inverse_projection, inverse_vp;
			if (!mat4_inverse(v, inverse_view) || !mat4_inverse(p, inverse_projection) ||
			    !mat4_inverse(vp, inverse_vp))
			{
				valid_ = false;
				return false;
			}
			Mat4 to_prev = mat4_identity();
			if (!reset && valid_)
				to_prev = mat4_mul(inverse_vp, previous_);
			Mat4 from_prev;
			if (!mat4_inverse(to_prev, from_prev))
			{
				valid_ = false;
				return false;
			}
			mat4_store(p, out.view_to_clip);
			mat4_store(inverse_projection, out.clip_to_view);
			mat4_store(to_prev, out.clip_to_prev);
			mat4_store(from_prev, out.prev_to_clip);
			// A right-handed projection has w = -z, so the camera looks down -Z.
			const double facing = p[2 * 4 + 3] < 0.0 ? -1.0 : 1.0;
			for (int i = 0; i < 3; ++i)
			{
				out.right[i] = static_cast<float>(inverse_view[i]);
				out.up[i] = static_cast<float>(inverse_view[4 + i]);
				out.forward[i] = static_cast<float>(inverse_view[8 + i] * facing);
				out.position[i] = static_cast<float>(inverse_view[12 + i]);
			}
			previous_ = vp;
			valid_ = true;
			return true;
		}

	private:
		Mat4 previous_{};
		bool valid_ = false;
	};
}

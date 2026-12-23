#pragma once

namespace reshade::api
{
	struct effect_runtime;
}

namespace ffxiv_framegen
{
	void draw_overlay(reshade::api::effect_runtime *runtime);
}

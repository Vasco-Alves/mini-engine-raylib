#include "editor/ui/toast.hpp"
#include "editor/ui/ui.hpp"

#include <imgui.h>
#include <algorithm>
#include <deque>

namespace editor::ui {

	namespace {

		struct Toast {
			ToastKind kind;
			std::string text;
			std::string channel;
			int count = 1;       // arrivals on this toast's channel while it was up
			double born = 0.0;   // fade-in starts here (not restarted by repeats)
			double expires = 0.0;
		};

		std::deque<Toast> s_Toasts;

		constexpr size_t kMaxToasts = 4;
		constexpr double kFade = 0.35;

		double lifetime(ToastKind kind) {
			// Problems stay up longer: they usually need reading.
			return (kind == ToastKind::Error || kind == ToastKind::Warning) ? 6.0 : 3.5;
		}

		void style(ToastKind kind, const char*& icon, ImVec4& color) {
			switch (kind) {
			case ToastKind::Success: icon = ICON_FA_CIRCLE_CHECK;         color = col::success; break;
			case ToastKind::Warning: icon = ICON_FA_TRIANGLE_EXCLAMATION; color = col::warning; break;
			case ToastKind::Error:   icon = ICON_FA_CIRCLE_XMARK;         color = col::danger;  break;
			default:                 icon = ICON_FA_CIRCLE_INFO;          color = col::info;    break;
			}
		}

	} // namespace

	void toast(ToastKind kind, std::string text, std::string_view channel) {
		// Before the first frame (no ImGui context yet) the clock reads 0; the
		// notice then simply shows from the first frame on.
		const double now = ImGui::GetCurrentContext() ? ImGui::GetTime() : 0.0;
		for (auto& t : s_Toasts) {
			const bool same_slot = channel.empty()
				? (t.channel.empty() && t.kind == kind && t.text == text)
				: (t.channel == channel && t.kind == kind);
			if (!same_slot) continue;
			if (!channel.empty() && t.text != text) {
				t.text = std::move(text);
				++t.count;
			}
			t.expires = now + lifetime(kind);
			return;
		}
		s_Toasts.push_back({ kind, std::move(text), std::string(channel), 1, now, now + lifetime(kind) });
		while (s_Toasts.size() > kMaxToasts) s_Toasts.pop_front();
	}

	void draw_toasts() {
		const double now = ImGui::GetTime();
		s_Toasts.erase(std::remove_if(s_Toasts.begin(), s_Toasts.end(),
			[now](const Toast& t) { return now >= t.expires; }), s_Toasts.end());
		if (s_Toasts.empty()) return;

		const ImGuiViewport* vp = ImGui::GetMainViewport();
		ImDrawList* dl = ImGui::GetForegroundDrawList();
		const float s = ui_scale();
		const float pad = 10.0f * s;
		const float gap = 8.0f * s;
		const float margin = 14.0f * s;
		const float max_text_w = 340.0f * s;
		const float rounding = 6.0f * s;
		float y = vp->WorkPos.y + vp->WorkSize.y - margin; // above the status bar (outside the work area)

		// Newest at the bottom, older ones stacked above.
		for (auto it = s_Toasts.rbegin(); it != s_Toasts.rend(); ++it) {
			const Toast& t = *it;
			const float alpha = (float)std::clamp(std::min(now - t.born, t.expires - now) / kFade, 0.0, 1.0);

			const char* icon;
			ImVec4 color;
			style(t.kind, icon, color);

			const std::string more = t.count > 1 ? "+" + std::to_string(t.count - 1) + " more in the Console" : "";
			const ImVec2 icon_sz = ImGui::CalcTextSize(icon);
			const ImVec2 text_sz = ImGui::CalcTextSize(t.text.c_str(), nullptr, false, max_text_w);
			const ImVec2 more_sz = more.empty() ? ImVec2(0.0f, 0.0f) : ImGui::CalcTextSize(more.c_str());
			const float body_w = std::max(text_sz.x, more_sz.x);
			const float body_h = text_sz.y + (more.empty() ? 0.0f : more_sz.y + 2.0f * s);
			const float w = pad + icon_sz.x + gap + body_w + pad;
			const float h = std::max(icon_sz.y, body_h) + pad * 1.6f;
			const ImVec2 mx(vp->WorkPos.x + vp->WorkSize.x - margin, y);
			const ImVec2 mn(mx.x - w, y - h);

			ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
			bg.w *= alpha;
			dl->AddRectFilled(ImVec2(mn.x + 2.0f, mn.y + 3.0f), ImVec2(mx.x + 2.0f, mx.y + 3.0f),
				ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, 0.35f * alpha)), rounding); // shadow
			dl->AddRectFilled(mn, mx, ImGui::GetColorU32(bg), rounding);
			dl->AddRect(mn, mx, ImGui::GetColorU32(col::alpha(col::border, alpha)), rounding);
			dl->AddRectFilled(mn, ImVec2(mn.x + 3.0f * s, mx.y), ImGui::GetColorU32(col::alpha(color, alpha)),
				rounding, ImDrawFlags_RoundCornersLeft);

			const float top = mn.y + (h - std::max(icon_sz.y, body_h)) * 0.5f;
			const float text_x = mn.x + pad + icon_sz.x + gap;
			dl->AddText(ImVec2(mn.x + pad, top), ImGui::GetColorU32(col::alpha(color, alpha)), icon);
			dl->AddText(nullptr, 0.0f, ImVec2(text_x, top),
				ImGui::GetColorU32(col::alpha(col::text, alpha)), t.text.c_str(), nullptr, max_text_w);
			if (!more.empty()) {
				dl->AddText(ImVec2(text_x, top + text_sz.y + 2.0f * s),
					ImGui::GetColorU32(col::alpha(col::text_faint, alpha)), more.c_str());
			}

			y = mn.y - 6.0f * s;
		}
	}

} // namespace editor::ui

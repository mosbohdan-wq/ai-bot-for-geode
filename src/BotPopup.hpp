#pragma once
#include "Bot.hpp"

class BotPopup : public geode::Popup {
protected:
	CCLabelBMFont* m_skillLabel = nullptr;
	CCLabelBMFont* m_statsLabel = nullptr;

	bool init() {
		if (!Popup::init(300.f, 210.f)) return false;
		this->setTitle("AI Bot");
		auto& bot = Bot::get();
		auto size = m_mainLayer->getContentSize();
		float cx = size.width / 2;

		m_skillLabel = CCLabelBMFont::create("", "bigFont.fnt");
		m_skillLabel->setScale(0.6f);
		m_skillLabel->setPosition({cx, size.height - 55});
		m_mainLayer->addChild(m_skillLabel);

		auto slider = Slider::create(this, menu_selector(BotPopup::onSlider), 0.8f);
		slider->setPosition({cx, size.height - 90});
		slider->setValue(bot.skill / 20.f);
		m_mainLayer->addChild(slider);

		auto lo = CCLabelBMFont::create("0 Noob", "goldFont.fnt");
		lo->setScale(0.5f);
		lo->setPosition({cx - 80, size.height - 112});
		m_mainLayer->addChild(lo);
		auto hi = CCLabelBMFont::create("20 Pro", "goldFont.fnt");
		hi->setScale(0.5f);
		hi->setPosition({cx + 80, size.height - 112});
		m_mainLayer->addChild(hi);

		auto toggler = CCMenuItemToggler::createWithStandardSprites(
			this, menu_selector(BotPopup::onToggle), 0.7f);
		toggler->toggle(bot.enabled);
		toggler->setPosition({60, 70});
		m_buttonMenu->addChild(toggler);

		auto onLabel = CCLabelBMFont::create("Bot on", "bigFont.fnt");
		onLabel->setScale(0.45f);
		onLabel->setAnchorPoint({0, 0.5f});
		onLabel->setPosition({80, 70});
		m_buttonMenu->addChild(onLabel);

		auto resetBtn = CCMenuItemSpriteExtra::create(
			ButtonSprite::create("Reset brain", 90, true, "bigFont.fnt", "GJ_button_06.png", 28.f, 0.5f),
			this, menu_selector(BotPopup::onReset));
		resetBtn->setPosition({cx + 55, 70});
		m_buttonMenu->addChild(resetBtn);

		m_statsLabel = CCLabelBMFont::create("", "chatFont.fnt");
		m_statsLabel->setScale(0.7f);
		m_statsLabel->setPosition({cx, 28});
		m_mainLayer->addChild(m_statsLabel);

		refresh();
		return true;
	}

	void refresh() {
		auto& bot = Bot::get();
		m_skillLabel->setString(fmt::format("Skill {} - {}", bot.skill, Bot::tierName(bot.skill)).c_str());
		m_statsLabel->setString(fmt::format("Attempts: {}   Best: {:.0f}%   {}",
			bot.attempts, bot.bestPercent, bot.beaten ? "BEATEN!" : "").c_str());
	}

	void onSlider(CCObject* sender) {
		float v = static_cast<SliderThumb*>(sender)->getValue();
		Bot::get().skill = std::clamp((int)std::round(v * 20.f), 0, 20);
		Mod::get()->setSavedValue<int>("skill", Bot::get().skill);
		refresh();
	}

	void onToggle(CCObject* sender) {
		// callback runs before the toggler flips, hence the "!"
		Bot::get().enabled = !static_cast<CCMenuItemToggler*>(sender)->isToggled();
		Bot::get().beaten = false;
	}

	void onReset(CCObject*) {
		Bot::get().resetBrain();
		refresh();
	}

public:
	static BotPopup* create() {
		auto ret = new BotPopup();
		if (ret->init()) {
			ret->autorelease();
			return ret;
		}
		CC_SAFE_DELETE(ret);
		return nullptr;
	}
};

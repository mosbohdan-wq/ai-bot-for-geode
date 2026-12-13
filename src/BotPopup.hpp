#pragma once
#include "Bot.hpp"

class BotPopup : public geode::Popup {
protected:
	CCLabelBMFont* m_skillLabel = nullptr;
	CCLabelBMFont* m_cpsLabel = nullptr;
	CCLabelBMFont* m_statsLabel = nullptr;

	CCLabelBMFont* addText(const char* text, const char* font, float scale, CCPoint pos) {
		auto l = CCLabelBMFont::create(text, font);
		l->setScale(scale);
		l->setPosition(pos);
		m_mainLayer->addChild(l);
		return l;
	}

	bool init() {
		if (!Popup::init(300.f, 280.f)) return false;
		this->setTitle("AI Bot");
		auto& bot = Bot::get();
		auto size = m_mainLayer->getContentSize();
		float cx = size.width / 2;
		float h = size.height;

		// --- skill slider ---
		m_skillLabel = addText("", "bigFont.fnt", 0.6f, {cx, h - 55});
		auto skillSlider = Slider::create(this, menu_selector(BotPopup::onSkill), 0.8f);
		skillSlider->setPosition({cx, h - 83});
		skillSlider->setValue(bot.skill / 50.f);
		m_mainLayer->addChild(skillSlider);
		addText("0 Noob", "goldFont.fnt", 0.5f, {cx - 80, h - 103});
		addText("50 Legendary", "goldFont.fnt", 0.5f, {cx + 80, h - 103});

		// --- clicks per second slider ---
		m_cpsLabel = addText("", "bigFont.fnt", 0.5f, {cx, h - 135});
		auto cpsSlider = Slider::create(this, menu_selector(BotPopup::onCps), 0.8f);
		cpsSlider->setPosition({cx, h - 160});
		cpsSlider->setValue((bot.maxCPS - 3) / 57.f);
		m_mainLayer->addChild(cpsSlider);
		addText("3", "goldFont.fnt", 0.5f, {cx - 80, h - 180});
		addText("60", "goldFont.fnt", 0.5f, {cx + 80, h - 180});

		// --- on/off + reset ---
		auto toggler = CCMenuItemToggler::createWithStandardSprites(
			this, menu_selector(BotPopup::onToggle), 0.7f);
		toggler->toggle(bot.enabled);
		toggler->setPosition({60, 62});
		m_buttonMenu->addChild(toggler);

		auto onLabel = CCLabelBMFont::create("Bot on", "bigFont.fnt");
		onLabel->setScale(0.45f);
		onLabel->setAnchorPoint({0, 0.5f});
		onLabel->setPosition({80, 62});
		m_buttonMenu->addChild(onLabel);

		auto resetBtn = CCMenuItemSpriteExtra::create(
			ButtonSprite::create("Reset brain", 90, true, "bigFont.fnt", "GJ_button_06.png", 28.f, 0.5f),
			this, menu_selector(BotPopup::onReset));
		resetBtn->setPosition({cx + 55, 62});
		m_buttonMenu->addChild(resetBtn);

		m_statsLabel = addText("", "chatFont.fnt", 0.7f, {cx, 24});

		refresh();
		return true;
	}

	void refresh() {
		auto& bot = Bot::get();
		m_skillLabel->setString(fmt::format("Skill {} - {}", bot.skill, Bot::tierName(bot.skill)).c_str());
		m_cpsLabel->setString(fmt::format("Max clicks per second (3-60): {}", bot.maxCPS).c_str());
		m_statsLabel->setString(fmt::format("Attempts: {}   Best: {:.0f}%   {}",
			bot.attempts, bot.bestPercent, bot.beaten ? "BEATEN!" : "").c_str());
	}

	void onSkill(CCObject* sender) {
		float v = static_cast<SliderThumb*>(sender)->getValue();
		Bot::get().skill = std::clamp((int)std::round(v * 50.f), 0, 50);
		Mod::get()->setSavedValue<int>("skill50", Bot::get().skill);
		refresh();
	}

	void onCps(CCObject* sender) {
		float v = static_cast<SliderThumb*>(sender)->getValue();
		Bot::get().maxCPS = std::clamp((int)std::round(3.f + v * 57.f), 3, 60);
		Mod::get()->setSavedValue<int>("maxcps", Bot::get().maxCPS);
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


#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include "Bot.hpp"
#include "BotPopup.hpp"

class $modify(BotPlayLayer, PlayLayer) {
	void setupHasCompleted() {
		PlayLayer::setupHasCompleted();
		Bot::get().load(this);
	}

	void postUpdate(float dt) {
		PlayLayer::postUpdate(dt);
		Bot::get().tick(this, dt);
	}

	void resetLevel() {
		PlayLayer::resetLevel();
		Bot::get().onReset(this);
	}

	void destroyPlayer(PlayerObject* player, GameObject* obj) {
		if (player == m_player1 && obj != m_anticheatSpike) {
			Bot::get().onDeath(this, obj);
		}
		PlayLayer::destroyPlayer(player, obj);
	}

	void levelComplete() {
		Bot::get().onComplete(this);
		PlayLayer::levelComplete();
	}

	void onQuit() {
		Bot::get().save();
		PlayLayer::onQuit();
	}
};

class $modify(BotPauseLayer, PauseLayer) {
	void customSetup() {
		PauseLayer::customSetup();
		auto spr = ButtonSprite::create("AI Bot", 60, true, "bigFont.fnt", "GJ_button_01.png", 30.f, 0.6f);
		auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(BotPauseLayer::onBot));

		if (auto menu = this->getChildByID("right-button-menu")) {
			menu->addChild(btn);
			menu->updateLayout();
		} else {
			auto m = CCMenu::create();
			m->addChild(btn);
			m->setPosition({CCDirector::get()->getWinSize().width - 60.f, 40.f});
			this->addChild(m);
		}
	}

	void onBot(CCObject*) {
		BotPopup::create()->show();
	}
};

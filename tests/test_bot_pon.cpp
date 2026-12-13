// Replay public mjai batches through the production parser. Build the sim
// snapshot directly from the fixture, never from the bot's tracked state.
#define main sanma_bot_production_main
#include "../bot/main.cpp"
#undef main
#include "players.h"
#include <sstream>

namespace {
using sim::PhysTile;
using sim::ActType;

void require(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

PhysTile tile(const std::string& s) { return {tileIndex(s), isRedFive(s)}; }

json discard(int actor, const std::string& name, bool drawn) {
    return {{"type","dahai"},{"actor",actor},{"pai",name},{"tsumogiri",drawn}};
}

struct Replay {
    Bot bot;
    sim::View v;
    json events = json::array();
    std::ostringstream log;
    sim::EvPlayer player;

    explicit Replay(bool defense) : player([&] {
        auto p = sim::evLiveProfile();
        p.pon = true;
        p.defense = defense;
        p.ponLogOut = &log;
        return p;
    }()) {
        bot.evPon = true;
        bot.defense = defense;
        events.push_back({{"type","start_game"},{"id",0}});
    }

    void draw(int seat, const std::string& name) {
        events.push_back({{"type","tsumo"},{"actor",seat},{"pai",name}});
        --v.drawable;
        ++v.draws[seat];
        if (!seat) {
            ++v.ownDraws;
            ++v.liveDraws;
            v.hasDrawn = true;
            v.drawn = tile(name);
            v.hand.push_back(v.drawn);
        }
    }

    void drop(int seat, const std::string& name, bool drawn = true) {
        events.push_back(discard(seat, name, drawn));
        auto x = tile(name);
        v.rivers[seat].push_back(x);
        ++v.discardCounts[seat][x.type];
        if (!seat) {
            auto it = std::find(v.hand.begin(), v.hand.end(), x);
            require(it != v.hand.end(), "missing discard");
            v.hand.erase(it);
            v.hasDrawn = false;
            v.ponCalledType = -1;
        }
    }

    void call(const json& echo) {
        events.push_back(echo);
        const auto x = v.rivers[1].back();
        v.rivers[1].pop_back();
        sim::MeldState meld{MeldKind::Pon, {x}, 1, x.type};
        for (int i = 0; i < 2; ++i) {
            auto it = std::find(v.hand.begin(), v.hand.end(), PhysTile{x.type,false});
            if (it == v.hand.end()) it = std::find(v.hand.begin(), v.hand.end(), PhysTile{x.type,true});
            require(it != v.hand.end(), "missing consumption");
            meld.tiles.push_back(*it);
            v.hand.erase(it);
        }
        v.melds[0].push_back(meld);
        ++v.callsMade;
        v.ponCalledType = x.type;
    }

    void startKyoku(const std::vector<std::string>& hand) {
        v = {};
        v.dealer = 1;
        v.honba = 1;
        v.drawable = 54;
        v.doraIndicators = {9};
        v.scores = {34000,35000,36000};
        for (const auto& name : hand) v.hand.push_back(tile(name));
        std::vector<std::string> hidden(13, "?");
        events.push_back({{"type","start_kyoku"},{"oya",1},{"bakaze","E"},{"honba",1},
                          {"scores",v.scores},{"dora_marker","1p"},{"tehai",{hand,hidden,hidden}}});
    }

    void start(const std::vector<std::string>& hand, bool previous = false) {
        startKyoku(hand);
        if (previous) {
            draw(1,"P");
            drop(1,"P");
            call({{"type","pon"},{"actor",0},{"target",1},{"pai","P"},{"consumed",{"P","P"}}});
            drop(0,"9m",false);
        }
        // Fifteen complete rounds give a short live-profile horizon without
        // overriding parameters, counters or remaining draws on either side.
        int n = 0;
        for (int t : {9,10,11,15,16,17,18,19,20,21,22,24,25,28,30,32,33,12,14}) {
            int copies = (t == 22 ? 3 : 4) - sim::countsOf(v.hand)[t] - sim::visibleCounts(v)[t];
            for (int i = 0; i < copies && n < 45; ++i, ++n) {
                int seat = (n + 1) % 3;
                draw(seat,tileName(t));
                drop(seat,tileName(t));
            }
        }
        require(n == 45, "short history");
    }

    json flush() {
        auto result = bot.process(events);
        events.clear();
        const auto ctx = bot.makeEvCtx();
        require(bot.counts() == sim::countsOf(v.hand) && ctx.redFives ==
                sim::redsOf(v.hand) + sim::redsOfMelds(v.melds[0]), "hand/reds");
        Counts reds{};
        for (auto x : v.hand) reds[x.type] += x.red;
        require(ctx.closedReds == reds && ctx.melds.size() == v.melds[0].size(), "closed reds/melds");
        for (size_t i = 0; i < ctx.melds.size(); ++i)
            require(ctx.melds[i].kind == MeldKind::Pon &&
                    ctx.melds[i].tiles == sim::toScoreMelds(v.melds[0])[i].tiles, "meld types");
        for (int p = 0; p < 3; ++p) {
            std::vector<PhysTile> river;
            for (auto& d : bot.seats[p].river) if (!d.called) river.push_back(tile(d.tile));
            require(river == v.rivers[p] && bot.scores.at(p) == v.scores[p], "rivers/scores");
        }
        require(bot.visible == sim::visibleCounts(v) && ctx.doraIndicators == v.doraIndicators &&
                bot.honbaValid && bot.honba == v.honba && bot.oya == v.dealer &&
                bot.wallLeft == v.drawable && ctx.junme == v.ownDraws &&
                ctx.seatWind == v.seatWind() && ctx.roundWind == v.roundWind, "table/junme");
        require(bot.pub.info() == sim::publicInfoOf(v) &&
                ctx.opponentPressure == (v.riichiDeclTile[1] >= 0), "public info/threat");
        require(bot.legalState(v.hasDrawn).ponCalledType == v.ponCalledType, "kuikae window");
        return result;
    }

    json respond(const std::string& name, ActType expected, bool reach = false) {
        draw(1,name);
        if (reach) {
            events.push_back({{"type","reach"},{"actor",1}});
            v.riichiDeclTile[1] = tileIndex(name);
            v.riichiDeclOrdinal[1] = v.rivers[1].size()+1;
        }
        drop(1,name);
        const auto reply = flush();
        const auto a = player.onDiscard(v,1,tile(name),reach);
        if (a.type != expected)
            throw std::runtime_error("unexpected sim response on " + name + ": " + log.str());
        if (expected == ActType::Pass) require(reply == json{{"type","none"}}, "pass");
        if (expected == ActType::Ron)
            require(reply == json{{"type","hora"},{"actor",0},{"target",1},{"pai",name}}, "ron priority");
        if (expected == ActType::Pon) {
            auto row = json::parse(log.str());
            require(row.at("diff") > 0 && row.at("discard") == bot.pendingPonDiscard, "pending");
            const auto base = tileName(tileIndex(name));
            const int red = row.at("chosenConsumeRed");
            require(reply == json{{"type","pon"},{"actor",0},{"target",1},{"pai",name},
                                  {"consumed",{base,base+(red ? "r" : "")}}}, "pon/consumption");
        }
        return reply;
    }

    void confirm(const json& echo) {
        call(echo);
        const auto reply = flush();
        const auto a = player.onDraw(v);
        require(a.type == ActType::Discard && a.tileType != v.ponCalledType &&
                reply.at("type") == "dahai" && reply.at("tsumogiri") == false &&
                tileIndex(reply.at("pai")) == a.tileType && bot.pendingPonDiscard == -1,
                "post-pon discard");
        drop(0,reply.at("pai"),false);
        require(flush().at("type") == "none", "discard echo");
    }
};

void run(bool defense) {
    const std::vector<std::string> white{"P","P","1p","2p","3p","4p","5p","6p","1s","2s","3s","W","1m"};
    Replay a(defense);
    a.start(white);
    a.confirm(a.respond("P",ActType::Pon));
    a.draw(1,"C"); a.drop(1,"C");
    a.draw(2,"F"); a.drop(2,"F");
    a.draw(0,"9s");
    auto reply = a.flush();
    auto action = a.player.onDraw(a.v);
    require(action.type == ActType::Discard && reply.at("type") == "dahai" &&
            tileIndex(reply.at("pai")) == action.tileType, "open draw");

    Replay b(defense);
    b.start({"5pr","5p","5p","1p","2p","3p","1s","2s","3s","1m","9m","S","W"});
    b.respond("5p",ActType::Pass,true);
    require(json::parse(b.log.str()).at("filterPass") == false, "filter");

    for (int variant : {0,1,2}) {
        Replay c(defense);
        if (variant == 0)
            c.start({"P","P","9m","5pr","5p","5p","3p","7p","E","E","1s","2s","3s"},true);
        else
            c.start({"P","P","9m",variant == 1 ? "5pr" : "5p","5p","7s","8s","E","E","1m","1s","2s","3s"},true);
        auto echo = c.respond(variant == 2 ? "5pr" : "5p",ActType::Pon);
        require(echo.at("consumed")[1] == (variant == 1 ? "5pr" : "5p"), "plain first");
        if (variant == 0) {
            // The retained red five is in hand but kuikae forbids it.
            for (int pending : {-1,13}) {
                Bot retry = c.bot;
                retry.pendingPonDiscard = pending;
                if (pending == 13) retry.honbaValid = false; // force invalid L
                const auto d = retry.process(json::array({echo}));
                require(d.at("type") == "dahai" && !d.at("tsumogiri").get<bool>() &&
                        tileIndex(d.at("pai")) != 13 &&
                        isLegal(retry.legalState(false), {DecisionWindow::Draw},
                                {LegalActionKind::Discard,tileIndex(d.at("pai"))}), "echo recovery");
                if (pending == -1)
                    require(tileIndex(d.at("pai")) == c.bot.pendingPonDiscard, "recomputed discard");
            }
        }
        c.confirm(echo);
    }

    Replay e(defense);
    auto win = white;
    win.back() = "W";
    e.start(win);
    e.respond("P",ActType::Ron);
    require(e.log.str().empty(), "ron reached pon evaluator");

    // U02 is enforced by the sim round engine after collecting responses.
    // Test the bot's outgoing response directly at the fourth kan boundary.
    auto fourKanReply = [&](bool split, bool ron) {
        Replay r(defense);
        r.startKyoku(ron ? win : white);
        auto dropDraw = [&](int seat, const char* name) {
            r.draw(seat,name);
            r.drop(seat,name);
        };
        int turn = 1;
        for (int i = 0; i < 4; ++i)
            for (auto name : {"7p","8p","9p","4s","6s","7s","8s","9s","9m"})
                dropDraw(turn++ % 3,name);
        auto kan = [&](int seat, const char* t, const char* marker) {
            r.draw(seat,"?");
            r.events.push_back({{"type","ankan"},{"actor",seat},{"consumed",{t,t,t,t}}});
            r.events.push_back({{"type","dora"},{"pai",marker}});
        };
        if (split) kan(1,"C","2p");
        dropDraw(1,"4p");
        if (!split) kan(2,"C","2p");
        kan(2,"E","3p");
        kan(2,"S","5p");
        kan(2,"F","6p");
        dropDraw(2,"P");
        auto result = r.bot.process(r.events);
        require(r.bot.totalKans() == 4 && r.bot.fourKanAbort() == split, "four kan setup");
        if (split) require(r.bot.pendingPonDiscard == -1, "pending pon on four kan abort");
        return result;
    };
    require(fourKanReply(false,false).at("type") == "pon", "single player four kans allow pon");
    require(fourKanReply(true,true) == json{{"type","hora"},{"actor",0},{"target",2},{"pai","P"}},
            "ron before four kan abort");
    require(fourKanReply(true,false) == json{{"type","none"}}, "no pon on four kan abort");

    Replay f(defense);
    f.start(white);
    f.respond("P",ActType::Pon);
    f.bot.process(json::array({{{"type","hora"},{"actor",2},{"target",1},{"pai","P"}}}));
    require(f.bot.phase == InputMachine::Phase::KyokuOver && f.bot.pendingPonDiscard == -1 &&
            f.player.ponCensusCounters().executed == 0, "cancel");
    f.events.push_back({{"type","end_kyoku"}});
    f.start(win);
    f.respond("P",ActType::Ron);
    require(f.bot.pendingPonDiscard == -1, "pending leaked");
}
} // namespace

int main() {
    for (bool defense : {false,true}) {
        try {
            run(defense);
            std::cout << "PASS bot pon replay defense=" << defense << '\n';
        } catch (const std::exception& e) {
            std::cerr << "FAIL bot pon replay defense=" << defense << " " << e.what() << '\n';
            return 1;
        }
    }
}

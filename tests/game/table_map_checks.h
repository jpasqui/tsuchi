// Checks of a map's entries that a manifest sets, and of the quest rows it adds, against the made-up game. Included
// inside the manifest checks of objects_test.cpp, after table_rows_checks.h, and uses what that function has.
{
    namespace r = t::row_list;
    // The engine's containers as the made-up game keeps them: up to 16 slots of `stride` bytes, with their bits inline.
    struct Sets {
        static uint64_t slot(uint64_t set, int32_t index, uint32_t stride) { return fake::get<uint64_t>(set + r::slots) + uint64_t(index) * stride; }
        static bool used(uint64_t set, int32_t index) { return fake::get<uint32_t>(set + r::used_bits) & (uint32_t(1) << index); }
        static int32_t add(uint64_t set, uint32_t stride) {
            if (!fake::get<uint64_t>(set + r::slots)) {
                void* block = tsuchi::game::engine_memory(16 * stride);
                std::memset(block, 0, 16 * stride);
                fake::put(set + r::slots, reinterpret_cast<uint64_t>(block));
            }
            const int32_t index = fake::get<int32_t>(set + r::slot_count);
            fake::put<int32_t>(set + r::slot_count, index + 1), fake::put<int32_t>(set + r::bit_count, index + 1);
            fake::put<uint32_t>(set + r::used_bits, fake::get<uint32_t>(set + r::used_bits) | uint32_t(1) << index);
            return index;
        }
    };
    static constexpr uint32_t kStride = 0x10, kValueAt = 0x8; // a name, then a whole number
    static int pairs_added = 0, quests_put = 0, quests_removed = 0;
    const auto old_add = t::fn::add_map_pair;
    const auto old_put = t::fn::quest_rows_put;
    const auto old_remove = t::fn::quest_rows_remove;
    t::fn::add_map_pair = [](void* header, void*, const void* key, const void* value) {
        ++pairs_added;
        const uint64_t set = reinterpret_cast<uint64_t>(header);
        for (int32_t i = 0; i < fake::get<int32_t>(set + r::slot_count); ++i) // a key the map has takes the new value
            if (Sets::used(set, i) && !std::memcmp(reinterpret_cast<void*>(Sets::slot(set, i, kStride)), key, 8)) {
                std::memcpy(reinterpret_cast<void*>(Sets::slot(set, i, kStride) + kValueAt), value, 4);
                return;
            }
        const uint64_t at = Sets::slot(set, Sets::add(set, kStride), kStride);
        std::memcpy(reinterpret_cast<void*>(at), key, 8), std::memcpy(reinterpret_cast<void*>(at + kValueAt), value, 4);
    };
    t::fn::quest_rows_put = [](void* set, void* pair) {
        ++quests_put;
        const void* const* given = static_cast<const void* const*>(pair);
        const uint64_t at = Sets::slot(reinterpret_cast<uint64_t>(set), Sets::add(reinterpret_cast<uint64_t>(set), t::quest_row_entry::size), t::quest_row_entry::size);
        std::memcpy(reinterpret_cast<void*>(at + t::quest_row_entry::name), given[0], 8);
        std::memcpy(reinterpret_cast<void*>(at + t::quest_row_entry::row), given[1], 8);
    };
    t::fn::quest_rows_remove = [](void* set, int32_t slot) {
        ++quests_removed;
        const uint64_t at = reinterpret_cast<uint64_t>(set);
        fake::put<uint32_t>(at + r::used_bits, fake::get<uint32_t>(at + r::used_bits) & ~(uint32_t(1) << slot));
    };

    // A table of quests: its rows are made from QuestDataTable, are enabled by a byte, and end with a map.
    constexpr int32_t kEnds = 0x20;
    const uint64_t quest_base = fake::engine_object(u"QuestDataTable", w.root), quest_type = fake::engine_object(u"QuestEtcData", w.root);
    fake::put(quest_type + t::struct_type::super, quest_base);
    fake::field(quest_type, u"bEnable", u"ByteProperty", int32_t(t::quest_row::enabled), 1);
    const uint64_t ends = fake::memory(0xA0);
    fake::put<uint64_t>(ends + t::property::kind, fake::kind_record(u"MapProperty"));
    fake::put(ends + t::property::name, fake::name(u"EndEventNames"));
    fake::put<int32_t>(ends + t::property::count, 1), fake::put<int32_t>(ends + t::property::element_bytes, int32_t(t::native_map::size));
    fake::put<int32_t>(ends + t::property::offset, kEnds);
    fake::put<uint64_t>(ends + t::map_property::key, fake::loose_field(u"NameProperty", 8));
    fake::put<uint64_t>(ends + t::map_property::value, fake::loose_field(u"IntProperty", 4));
    fake::put<uint32_t>(ends + t::map_property::value_offset, kValueAt), fake::put<uint32_t>(ends + t::map_property::stride, kStride);
    {
        uint64_t link = quest_type + t::struct_type::properties;
        while (fake::get<uint64_t>(link)) link = fake::get<uint64_t>(link) + t::property::next;
        fake::put<uint64_t>(link, ends);
    }
    const uint64_t quests = fake::object(u"Quests", fake::get<uint64_t>(w.creature_table + t::object::class_), 0x60), stock = fake::memory(kRowBytes);
    fake::put(quests, fake::get<uint64_t>(w.creature_table)), fake::put(quests + t::data_table::row_struct, quest_type);
    sheets.rows[{quests, row_name(u"UnlockArea002")}] = stock;
    fake::put<uint8_t>(stock + t::quest_row::enabled, 1);
    // When a save takes the quest on: one OnFirstGame, a list of one byte of the enum, at 0x10.
    constexpr int32_t kTriggers = 0x10;
    const uint64_t trigger_enum = fake::object(u"EQuestTriggerType", w.root, 0x80), trigger_names = fake::memory(2 * t::enum_entry::size);
    fake::put(trigger_names, fake::name(u"EQuestTriggerType::OnCreate")), fake::put<int64_t>(trigger_names + t::enum_entry::value, 0);
    fake::put(trigger_names + t::enum_entry::size, fake::name(u"EQuestTriggerType::OnFirstGame"));
    fake::put<int64_t>(trigger_names + t::enum_entry::size + t::enum_entry::value, 1);
    fake::put(trigger_enum + t::enum_type::names + t::array::data, trigger_names);
    fake::put<int32_t>(trigger_enum + t::enum_type::names + t::array::count, 2), fake::put<int32_t>(trigger_enum + t::enum_type::names + t::array::max, 2);
    fake::field(quest_type, u"TriggerTypes", u"ArrayProperty", kTriggers, 0x10, fake::loose_field(u"ByteProperty", 1, trigger_enum));
    const uint64_t first_game = fake::memory(8);
    fake::put<uint8_t>(first_game, 1);
    fake::put(stock + kTriggers + t::array::data, first_game), fake::put<int32_t>(stock + kTriggers + t::array::count, 1);
    fake::put<int32_t>(stock + kTriggers + t::array::max, 1);
    fake::put<int32_t>(stock + kEnds + t::native_map::first_free, -1);
    // Names as the framework makes them from text.
    const auto named = [](const char* text) {
        tsuchi::game::Name made{};
        tsuchi::game::name_from_utf8(text, made);
        return made;
    };
    const tsuchi::game::Name unlock = named("UnlockArea"), extra = named("Extra");
    {
        const int32_t two = 2;
        t::fn::add_map_pair(reinterpret_cast<void*>(stock + kEnds), reinterpret_cast<void*>(ends), &unlock, &two);
    }
    std::vector<uint8_t> stock_map(t::native_map::size);
    std::memcpy(stock_map.data(), reinterpret_cast<void*>(stock + kEnds), stock_map.size());
    const std::u16string quests_path = u"/G/Quests.Quests";
    const uint64_t quests_key = fake::engine_name(const_cast<char16_t*>(quests_path.data()), quests_path.size(), 1);
    shelf.assets[quests_key] = quests;
    // The quest manager, with nothing of a mod's yet.
    const uint64_t instance_at = fake::main_image() + t::data::game_instance, instance_was = fake::get<uint64_t>(instance_at);
    const uint64_t instance = fake::memory(0x100), manager = fake::memory(0x100), manager_rows = manager + t::quest_manager::rows;
    fake::put(instance_at, instance), fake::put(instance + t::game_instance::quest_manager, manager);

    const auto quest_row = [&](const char16_t* name) {
        const auto found = sheets.rows.find({quests, row_name(name)});
        return found == sheets.rows.end() ? uint64_t(0) : found->second;
    };
    // The value of a key in a row's map, or -1 for none.
    const auto value_in = [&](uint64_t row, tsuchi::game::Name key) {
        const uint64_t set = row + kEnds;
        for (int32_t i = 0; row && i < fake::get<int32_t>(set + r::slot_count); ++i)
            if (Sets::used(set, i) && !std::memcmp(reinterpret_cast<void*>(Sets::slot(set, i, kStride)), &key, 8))
                return int(fake::get<int32_t>(Sets::slot(set, i, kStride) + kValueAt));
        return -1;
    };
    const auto entries_in = [&](uint64_t row) {
        int count = 0;
        for (int32_t i = 0; i < fake::get<int32_t>(row + kEnds + r::slot_count); ++i) count += Sets::used(row + kEnds, i);
        return count;
    };
    // The row the manager keeps under a name, or 0.
    const auto managed = [&](const char* name) {
        const tsuchi::game::Name wanted = named(name);
        for (int32_t i = 0; i < fake::get<int32_t>(manager_rows + r::slot_count); ++i) {
            const uint64_t at = Sets::slot(manager_rows, i, t::quest_row_entry::size);
            if (Sets::used(manager_rows, i) && !std::memcmp(reinterpret_cast<void*>(at + t::quest_row_entry::name), &wanted, 8))
                return fake::get<uint64_t>(at + t::quest_row_entry::row);
        }
        return uint64_t(0);
    };
    const auto stop = [](const char* id) {
        tsuchi::ModRecord* record = tsuchi::find_mod(id);
        if (record && record->context) tsuchi::mod_stop(record->context);
    };
    const unsigned maps = tsuchi::table_maps(), given = tsuchi::quest_rows();

    // A new quest copies the stock one and waits for its own entries; one that is off is not given to the manager.
    const std::string quests_one = R"(, "add": {)"
                                   R"("quests.one:unlock5": {"kind": "table_row", "to": {"table": "/G/Quests.Quests"}, "from": "UnlockArea002", "set": {"EndEventNames": {"entries": {"UnlockArea": 5, "Extra": 7}}}},)"
                                   R"("quests.one:off": {"kind": "table_row", "to": {"table": "/G/Quests.Quests"}, "from": "UnlockArea002", "set": {"bEnable": 0}}},)"
                                   R"("change": [{"target": {"table": "/G/Quests.Quests", "row": "UnlockArea002"}, "set": {"EndEventNames": {"entries": {"UnlockArea": 3}}}}])";
    plain("quests.one", "1.0.0", quests_one);
    // Started later: its entries for the stock quest are the ones the game reads.
    plain("quests.two", "1.0.0", R"(, "requires": {"quests.one": "*"}, "change": [{"target": {"table": "/G/Quests.Quests", "row": "UnlockArea002"}, "set": {"EndEventNames": {"entries": {"UnlockArea": 9}}}}])");
    plain("quests.empty", "1.0.0", R"(, "change": [{"target": {"table": "/G/Quests.Quests", "row": "UnlockArea002"}, "set": {"EndEventNames": {"entries": {}}}}])");
    plain("quests.list", "1.0.0", R"(, "change": [{"target": {"table": "/G/Quests.Quests", "row": "UnlockArea002"}, "set": {"EndEventNames": {"entries": {"UnlockArea": [5]}}}}])");
    plain("quests.nomap", "1.0.0", R"(, "change": [{"target": {"table": "/G/Quests.Quests", "row": "UnlockArea002"}, "set": {"bEnable": {"entries": {"UnlockArea": 5}}}}])");
    plain("quests.badkey", "1.0.0", R"(, "change": [{"target": {"table": "/G/Quests.Quests", "row": "UnlockArea002"}, "set": {"EndEventNames": {"entries": {"UnlockArea": "Five"}}}}])");
    const char* const quest_mods[] = {"quests.one", "quests.two", "quests.empty", "quests.list", "quests.nomap", "quests.badkey"};
    CHECK(tsuchi::find_mods() == TSUCHI_OK);
    const std::string malformed = "mod.json: \"tables\": a map's entries are {\"entries\": {\"<key>\": value}}, with at least one entry, each value a number, true or false, or text";
    CHECK(problem("quests.empty") == malformed && problem("quests.list") == malformed);
    tsuchi::start_mods();
    const uint64_t unlock5 = quest_row(u"quests.one:unlock5"), off = quest_row(u"quests.one:off");
    CHECK(problem("quests.one") == "<running>" && problem("quests.two") == "<running>" && unlock5 && off);
    CHECK(value_in(unlock5, unlock) == 5 && value_in(unlock5, extra) == 7 && entries_in(unlock5) == 2);
    CHECK(value_in(stock, unlock) == 9 && entries_in(stock) == 1 && pairs_added == 5); // the stock pair, then two, one and one built by the engine's own function
    CHECK(managed("quests.one:unlock5") == unlock5 && !managed("quests.one:off") && quests_put == 1);
    CHECK(problem("quests.nomap") == "mod.json: \"tables\": /G/Quests.Quests, row UnlockArea002, field bEnable: it is no map, or a key or a value is of the wrong kind for it");
    CHECK(problem("quests.badkey") == "mod.json: \"tables\": /G/Quests.Quests, row UnlockArea002, field EndEventNames: it is no map, or a key or a value is of the wrong kind for it");
    CHECK(tsuchi::table_maps() == maps + 3 && tsuchi::quest_rows() == given + 1);

    // A save begun before the mod has not taken the OnFirstGame row on: in a world of the story, it goes on the save's
    // list of quests to take on, once, and not when the save has it among its quests or its ended ones.
    {
        const uint64_t save_type = fake::engine_object(u"CarrotSaveGame_Quest", w.root);
        fake::field(save_type, u"ReservedCreateNames", u"ArrayProperty", 0x30, 0x10, fake::loose_field(u"NameProperty", 8));
        const auto name_map = [&](const char16_t* name, int32_t offset) {
            const uint64_t map = fake::memory(0xA0);
            fake::put<uint64_t>(map + t::property::kind, fake::kind_record(u"MapProperty"));
            fake::put(map + t::property::name, fake::name(name));
            fake::put<int32_t>(map + t::property::count, 1), fake::put<int32_t>(map + t::property::element_bytes, int32_t(t::native_map::size));
            fake::put<int32_t>(map + t::property::offset, offset);
            fake::put<uint64_t>(map + t::map_property::key, fake::loose_field(u"NameProperty", 8));
            fake::put<uint64_t>(map + t::map_property::value, fake::loose_field(u"IntProperty", 4));
            fake::put<uint32_t>(map + t::map_property::value_offset, kValueAt), fake::put<uint32_t>(map + t::map_property::stride, kStride);
            uint64_t link = save_type + t::struct_type::properties;
            while (fake::get<uint64_t>(link)) link = fake::get<uint64_t>(link) + t::property::next;
            fake::put<uint64_t>(link, map);
        };
        const int32_t kActive = 0x40, kEnded = 0x40 + int32_t(t::native_map::size);
        name_map(u"ActiveQuests", kActive), name_map(u"EndList", kEnded);
        const uint64_t save = fake::object(u"QuestSave", save_type, 0x200);
        fake::put<int32_t>(save + kActive + t::native_map::first_free, -1), fake::put<int32_t>(save + kEnded + t::native_map::first_free, -1);
        fake::put(instance + t::game_instance::saves + 16, save);
        const uint64_t context_at = fake::main_image() + t::data::game_context, context_was = fake::get<uint64_t>(context_at), context = fake::memory(0x100);
        fake::put(context_at, context), fake::put<uint8_t>(context + t::game_context::rule, uint8_t(t::constant::rule_story));
        const auto old_flags = t::fn::story_flags;
        static uint64_t flags = 0;
        t::fn::story_flags = [](void*) { return flags; };
        const tsuchi::game::Name unlock5_name = named("quests.one:unlock5");
        const auto reserved = [&] {
            std::string listed;
            for (int32_t i = 0; i < fake::get<int32_t>(save + 0x30 + t::array::count); ++i)
                listed += !std::memcmp(reinterpret_cast<void*>(fake::get<uint64_t>(save + 0x30 + t::array::data) + 8 * uint64_t(i)), &unlock5_name, 8) ? "unlock5 " : "other ";
            return listed;
        };
        const unsigned taken = tsuchi::quest_rows_taken_on();
        flags = t::constant::story_of_olimar; // Olimar's tale: left alone
        tsuchi::quest_rows_take_on();
        CHECK(reserved().empty() && tsuchi::quest_rows_taken_on() == taken);
        flags = 0;
        tsuchi::quest_rows_take_on();
        CHECK(reserved() == "unlock5 " && tsuchi::quest_rows_taken_on() == taken + 1);
        tsuchi::quest_rows_take_on(); // a later world: already on the list
        CHECK(reserved() == "unlock5 " && tsuchi::quest_rows_taken_on() == taken + 1);
        // The game takes it on: off the list and among the save's quests. Later worlds leave it, and so do ended ones.
        fake::put<int32_t>(save + 0x30 + t::array::count, 0);
        const int32_t one = 1;
        t::fn::add_map_pair(reinterpret_cast<void*>(save + kActive), nullptr, &unlock5_name, &one);
        tsuchi::quest_rows_take_on();
        CHECK(reserved().empty() && tsuchi::quest_rows_taken_on() == taken + 1);
        fake::put<uint32_t>(save + kActive + r::used_bits, 0);
        t::fn::add_map_pair(reinterpret_cast<void*>(save + kEnded), nullptr, &unlock5_name, &one);
        tsuchi::quest_rows_take_on();
        CHECK(reserved().empty() && tsuchi::quest_rows_taken_on() == taken + 1);
        // Outside the story nothing is taken on.
        fake::put<uint32_t>(save + kEnded + r::used_bits, 0);
        fake::put<uint8_t>(context + t::game_context::rule, uint8_t(t::constant::rule_story + 1));
        tsuchi::quest_rows_take_on();
        CHECK(reserved().empty() && tsuchi::quest_rows_taken_on() == taken + 1);
        fake::put(context_at, context_was), fake::put(instance + t::game_instance::saves + 16, uint64_t(0));
        t::fn::story_flags = old_flags;
    }

    // The mod started later stops: the earlier mod's entries are the ones the game reads again.
    stop("quests.two");
    CHECK(value_in(stock, unlock) == 3 && entries_in(stock) == 1 && tsuchi::table_maps() == maps + 2);
    // Every mod stops: the quest leaves the manager, the stock map is back byte for byte, and the new rows stay as
    // copies of the stock one.
    tsuchi::forget_mods();
    CHECK(!managed("quests.one:unlock5") && quests_removed == 1 && tsuchi::quest_rows() == given && tsuchi::table_maps() == maps);
    CHECK(!std::memcmp(stock_map.data(), reinterpret_cast<void*>(stock + kEnds), stock_map.size()) && value_in(stock, unlock) == 2);
    CHECK(quest_row(u"quests.one:unlock5") == unlock5 && value_in(unlock5, unlock) == 2 && entries_in(unlock5) == 1);
    // The mod starts again in the same run: its row is given to the manager again, with its entries.
    for (const char* id : quest_mods) disk.files.erase(mods_at + id + "/mod.json");
    plain("quests.one", "1.0.0", quests_one);
    CHECK(tsuchi::find_mods() == TSUCHI_OK);
    tsuchi::start_mods();
    CHECK(problem("quests.one") == "<running>" && managed("quests.one:unlock5") == unlock5 && quests_put == 2 && value_in(unlock5, unlock) == 5);
    // A map can be taken back by its path, like a length.
    CHECK(tsuchi::host.datatable->restore(tsuchi::find_mod("quests.one")->context, TSUCHI_Object{to_handle(quests)}, "UnlockArea002", "EndEventNames") == TSUCHI_OK &&
          value_in(stock, unlock) == 2);
    tsuchi::forget_mods();
    CHECK(!managed("quests.one:unlock5") && tsuchi::quest_rows() == given && tsuchi::table_maps() == maps &&
          !std::memcmp(stock_map.data(), reinterpret_cast<void*>(stock + kEnds), stock_map.size()));

    disk.files.erase(mods_at + "quests.one/mod.json");
    shelf.assets.erase(quests_key);
    fake::put(instance_at, instance_was);
    t::fn::add_map_pair = old_add, t::fn::quest_rows_put = old_put, t::fn::quest_rows_remove = old_remove;
    logged.lines.clear();
}

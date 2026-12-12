static int check_spotify_live(const fs::path &root) {
    // These menu actions run against an idle engine only; no media controller, helper or capture starts.
    g_engine.stop();
    g_engine.start(&logf, {{L"Spotify", "", false, 1}}, {}, false, 35, 0);
    g_has_local = false;
    g_spotify_station = 0;
    g_user_paused = true;
    put(root/L"radio.ini", "spotify=1\r\nspotify_player=app\r\nspotify_launch=0\r\nforeign=keep\r\n");
    g_cfg = load_config((root/L"radio.ini").wstring());
    auto save = [](const char *key, const char *old, const char *next) {
        return save_option(*fm::menu::field(key), old, next);
    };
    REQUIRE(save("spotify","1","0").empty());
    REQUIRE(!g_cfg.spotify && g_engine.visible_count()==1 && g_engine.station_off(0));
    REQUIRE(g_has_local && g_engine.station_count()==2 && g_engine.station_index()==1);
    REQUIRE(g_engine.station_name(1)==L"Local Music" && g_saved_source=="Local Music" && g_user_paused);
    for (int i=0;i<3;++i) {
        REQUIRE(save("spotify","0","1").empty());
        REQUIRE(g_spotify_station==0 && g_engine.station_count()==2 && !g_engine.station_off(0) && g_engine.station_index()==1);
        REQUIRE(save("spotify","1","0").empty());
    }
    REQUIRE(save("spotify_player","app","browser").empty());
    REQUIRE(save("spotify_launch","0","1").empty());
    REQUIRE(g_cfg.spotify_player=="browser" && g_cfg.spotify_launch && get(root/L"radio.ini").find("foreign=keep")!=std::string::npos);

    g_engine.stop();
    g_engine.start(&logf, {{L"Local Music",""}, {L"Spotify","plex:spotify",true}}, {}, false, 35, 0);
    g_has_local = true;
    g_spotify_station = -1;
    REQUIRE(save("spotify","0","1").empty());
    REQUIRE(g_spotify_station==2 && g_engine.visible_count()==3); // don't adopt a same-name Plex slot
    REQUIRE(save("spotify","1","0").empty() && !g_engine.station_off(1));
    g_engine.stop();
    std::vector<fm::Station> crowded(fm::RadioEngine::kMaxLibraryStations,{L"Library","plex:x",true});
    crowded[0]={L"Local Music",""};
    g_engine.start(&logf,std::move(crowded),{},false,35,0);
    g_has_local=true; g_spotify_station=-1;
    REQUIRE(!can_add_nonlocal_source());
    REQUIRE(save("spotify","0","1").empty() && g_cfg.spotify);
    REQUIRE(g_spotify_station==fm::RadioEngine::kMaxLibraryStations && !can_add_nonlocal_source());
    REQUIRE(save("spotify","1","0").empty() && g_engine.visible_count()==fm::RadioEngine::kMaxLibraryStations);
    fm::SpotifySelection selection;
    selection.preferences("app",false);
    auto a=selection.select(1);
    REQUIRE(fm::SpotifySelection::player(a)=="app" && !fm::SpotifySelection::launch(a));
    selection.preferences("browser",true);
    REQUIRE(selection.select(1)==a); // the existing session and its launch decision stay put
    selection.select(0);
    auto b=selection.select(1);
    REQUIRE(b!=a && fm::SpotifySelection::player(b)=="browser" && fm::SpotifySelection::launch(b));
    std::cout << "PASS: Spotify toggles, stable slots, fallback, capacity, and next-selection preferences (offline).\n";
    return 0;
}

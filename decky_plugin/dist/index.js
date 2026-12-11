// Decky Loader QAM Frontend Bundle for Steam Frame OpenXR Toolkit (zero build step required)
(function () {
  const DFL = window.DFL || {};
  const React = window.SP_REACT;
  if (!React) return;
  const h = React.createElement;

  function Content({ serverAPI }) {
    const [games, setGames] = React.useState([]);
    const [telem, setTelem] = React.useState(null);
    const [selApp, setSelApp] = React.useState(null);

    const refresh = React.useCallback(async () => {
      if (!serverAPI) return;
      const g = await serverAPI.callPluginMethod("list_games", {});
      if (g && g.success) {
        setGames(g.result);
        if (!selApp && g.result.length > 0) {
          const sup = g.result.find((x) => x.supported) || g.result[0];
          setSelApp(sup.appid);
        }
      }
      const t = await serverAPI.callPluginMethod("get_telemetry", {});
      if (t && t.success) setTelem(t.result);
    }, [serverAPI, selApp]);

    React.useEffect(() => {
      refresh();
      const id = setInterval(refresh, 1500);
      return () => clearInterval(id);
    }, [refresh]);

    const curGame = games.find((x) => x.appid === selApp);
    const hw = (telem && telem.hardware) || {};
    const ly = (telem && telem.layer) || null;

    return h("div", { style: { padding: "8px 12px", fontSize: "13px" } }, [
      h("div", { key: "hdr", style: { marginBottom: "10px", padding: "8px", background: "#1b2636", borderRadius: "6px" } }, [
        h("div", { key: "t1", style: { fontWeight: "bold", color: "#58d5ff" } },
          ly ? `Live: ${ly.fps} FPS (${ly.app_eye[0]}->${ly.compositor_eye[0]} ${ly.mode})` : "No active OpenXR game"),
        h("div", { key: "t2", style: { color: "#b8c7d9", marginTop: "4px" } },
          `VPH: ${hw.total_vph_w || "--"} W | GPU: ${hw.gpu_w || "--"} W (${hw.gpu_temp_c || "--"}C)`),
      ]),
      curGame && h("div", { key: "ctrl" }, [
        h("div", { key: "gn", style: { fontWeight: "bold", marginBottom: "6px" } }, `${curGame.name} (${curGame.appid})`),
        DFL.ButtonItem && h(DFL.ButtonItem, {
          key: "tog",
          layout: "below",
          onClick: async () => {
            await serverAPI.callPluginMethod("apply_preset", {
              appid: curGame.appid,
              preset: curGame.enabled ? "disable" : "120hz_optical",
            });
            refresh();
          },
        }, curGame.enabled ? "Disable OpenXR Upscaler" : "Enable 120Hz SGSR1 Optical 1:1"),
      ]),
    ]);
  }

  window.sfVrToolkitDeckyPlugin = function (serverAPI) {
    return {
      title: h("div", null, "Steam Frame OpenXR Toolkit"),
      content: h(Content, { serverAPI }),
      icon: h("span", null, "XR"),
    };
  };
})();

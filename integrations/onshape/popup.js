(() => {
  "use strict";

  const DEFAULT_SETTINGS = {
    enabled: true,
    mousePreset: "onshape",
    defaultAction: "orbit",
    orbitGain: 1.0,
    panGain: 1.0,
    zoomGain: 1.0,
    invertOrbitX: false,
    invertOrbitY: false,
    invertPanX: false,
    invertPanY: false,
    invertZoom: false,
    responseStyle: "motivity",
    responseMidpoint: 1.0,
    responseGrowth: 1.0,
    responseLimit: 1.5,
  };

  const els = {
    enabled: document.getElementById("enabled"),
    mousePreset: document.getElementById("mousePreset"),
    actionOrbit: document.getElementById("actionOrbit"),
    actionPan: document.getElementById("actionPan"),
    orbitGain: document.getElementById("orbitGain"),
    orbitGainValue: document.getElementById("orbitGainValue"),
    panGain: document.getElementById("panGain"),
    panGainValue: document.getElementById("panGainValue"),
    zoomGain: document.getElementById("zoomGain"),
    zoomGainValue: document.getElementById("zoomGainValue"),
    invertOrbitX: document.getElementById("invertOrbitX"),
    invertOrbitY: document.getElementById("invertOrbitY"),
    invertPanX: document.getElementById("invertPanX"),
    invertPanY: document.getElementById("invertPanY"),
    invertZoom: document.getElementById("invertZoom"),
    resetBtn: document.getElementById("resetBtn"),
    statusText: document.getElementById("statusText"),
  };

  let statusTimer = null;

  function showSaved() {
    els.statusText.classList.add("visible");
    if (statusTimer) clearTimeout(statusTimer);
    statusTimer = setTimeout(() => {
      els.statusText.classList.remove("visible");
    }, 900);
  }

  function render(settings) {
    els.enabled.checked = Boolean(settings.enabled);
    els.mousePreset.value = settings.mousePreset;

    const isPan = settings.defaultAction === "pan";
    els.actionOrbit.classList.toggle("active", !isPan);
    els.actionPan.classList.toggle("active", isPan);

    els.orbitGain.value = settings.orbitGain;
    els.orbitGainValue.textContent = `${Number(settings.orbitGain).toFixed(2)}×`;

    els.panGain.value = settings.panGain;
    els.panGainValue.textContent = `${Number(settings.panGain).toFixed(2)}×`;

    els.zoomGain.value = settings.zoomGain;
    els.zoomGainValue.textContent = `${Number(settings.zoomGain).toFixed(2)}×`;

    els.invertOrbitX.checked = Boolean(settings.invertOrbitX);
    els.invertOrbitY.checked = Boolean(settings.invertOrbitY);
    els.invertPanX.checked = Boolean(settings.invertPanX);
    els.invertPanY.checked = Boolean(settings.invertPanY);
    els.invertZoom.checked = Boolean(settings.invertZoom);
  }

  function save(patch) {
    chrome.storage.sync.set(patch, () => {
      if (!chrome.runtime.lastError) showSaved();
    });
  }

  chrome.storage.sync.get(DEFAULT_SETTINGS, (items) => {
    render({ ...DEFAULT_SETTINGS, ...items });
  });

  els.enabled.addEventListener("change", () => save({ enabled: els.enabled.checked }));
  els.mousePreset.addEventListener("change", () => save({ mousePreset: els.mousePreset.value }));

  els.actionOrbit.addEventListener("click", () => {
    els.actionOrbit.classList.add("active");
    els.actionPan.classList.remove("active");
    save({ defaultAction: "orbit" });
  });

  els.actionPan.addEventListener("click", () => {
    els.actionPan.classList.add("active");
    els.actionOrbit.classList.remove("active");
    save({ defaultAction: "pan" });
  });

  for (const [key, valEl] of [
    ["orbitGain", els.orbitGainValue],
    ["panGain", els.panGainValue],
    ["zoomGain", els.zoomGainValue],
  ]) {
    const input = els[key];
    input.addEventListener("input", () => {
      const num = parseFloat(input.value);
      valEl.textContent = `${num.toFixed(2)}×`;
      save({ [key]: num });
    });
  }

  for (const key of [
    "invertOrbitX",
    "invertOrbitY",
    "invertPanX",
    "invertPanY",
    "invertZoom",
  ]) {
    els[key].addEventListener("change", () => save({ [key]: els[key].checked }));
  }

  els.resetBtn.addEventListener("click", () => {
    render(DEFAULT_SETTINGS);
    save({ ...DEFAULT_SETTINGS });
  });
})();

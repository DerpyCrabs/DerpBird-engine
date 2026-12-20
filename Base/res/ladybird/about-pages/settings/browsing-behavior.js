const enableAutoscroll = document.querySelector("#enable-autoscroll");
const enablePrimaryPaste = document.querySelector("#enable-primary-paste");
const enablePrimaryPasteGroup = document.querySelector("#enable-primary-paste-group");
const videoSuperResolution = document.querySelector("#video-super-resolution");

let BROWSING_BEHAVIOR = {};

const loadFeatures = features => {
    enablePrimaryPasteGroup.classList.toggle("hidden", !features?.primaryPaste);
};

const loadSettings = settings => {
    if (videoSuperResolution && Array.isArray(settings.configVariableDefinitions)) {
        const entry = settings.configVariableDefinitions.find(v => v.name === "media.video_super_resolution");
        if (entry && typeof entry.value === "string" && videoSuperResolution.value !== entry.value) {
            videoSuperResolution.value = entry.value;
        }
    }

    if (!Object.hasOwn(settings, "browsingBehavior")) {
        return;
    }

    BROWSING_BEHAVIOR = settings.browsingBehavior || {};

    enableAutoscroll.checked = !!BROWSING_BEHAVIOR.enableAutoscroll;
    enablePrimaryPaste.checked = !!BROWSING_BEHAVIOR.enablePrimaryPaste;
};

function addChangeHandler(input, name) {
    input.addEventListener("change", () => {
        BROWSING_BEHAVIOR[name] = input.checked;
        ladybird.sendMessage("setBrowsingBehavior", BROWSING_BEHAVIOR);
    });
}

addChangeHandler(enableAutoscroll, "enableAutoscroll");
addChangeHandler(enablePrimaryPaste, "enablePrimaryPaste");

document.addEventListener("WebUIMessage", event => {
    if (event.detail.name === "loadFeatures") {
        loadFeatures(event.detail.data);
    } else if (event.detail.name === "loadSettings") {
        loadSettings(event.detail.data);
    }
});

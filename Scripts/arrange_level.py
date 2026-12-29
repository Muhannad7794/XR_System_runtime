"""Creates the calibration asset and puts the level Main in order.

Run in the Unreal Editor with the level Main open:
    Tools > Execute Python Script...

What it does
    1. Creates /Game/Calibration/DA_SpatialCalibration, imports
       Calibration/spatial_calibration.json and assigns the asset.
    2. Sorts the layers: AR_Objects holds AR objects only. Helpers that must stay
       off the LED wall go to Wall_Hidden, the two test objects get a layer each.
    3. Empties the hand-made Show Only lists of the CG scene captures.
    4. Removes three unused helper actors.
    5. Sorts the actors into folders.
    6. Moves the drift marker assets into /Game/Validation.

The script can be run again without harm. It does not save the level: check the
result first, then save. Steps 2 to 5 can be undone with Ctrl+Z.
"""

import unreal

CALIBRATION_FOLDER = "/Game/Calibration"
CALIBRATION_NAME = "DA_SpatialCalibration"

# Actor label -> (layers to leave, layers to join)
LAYERS = {
    "LiveAction_budle": (["AR_Objects"], ["Wall_Hidden"]),
    "test_plane": (["AR_Objects"], ["Test_Plane", "Wall_Hidden"]),
    "DriftMarker": (["AR_Objects"], ["Test_Marker", "Wall_Hidden"]),
}

CG_CAPTURES = ["CG_ColorCapture", "CG_DepthCapture"]
UNUSED_ACTORS = ["Depth_Plane", "RGB_PLane", "NDI_RGB_Actor"]

FOLDERS = {
    "compositing": [
        "01_MainComp", "02_plate_Feed", "LiveAction_budle", "DepthReprojectionActor",
        "NDI_Depth_Actor", "NDI_Sender_Actor", "BP_SDIOutput",
    ],
    "validation": ["DriftMarker", "test_plane"],
}
AR_LAYER = "AR_Objects"
AR_FOLDER = "AR_objects"
RENAMED_FOLDERS = {"3D_elements": "environment"}

MOVED_ASSETS = {
    "/Game/T_DriftMarker_ID49": "/Game/Validation/T_DriftMarker_ID49",
    "/Game/Occlusion_System/Materials/M_riftMarker": "/Game/Validation/M_DriftMarker",
}

assets = unreal.get_editor_subsystem(unreal.EditorAssetSubsystem)
actors_api = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
layers_api = unreal.get_editor_subsystem(unreal.LayersSubsystem)
problems = []


def info(text):
    unreal.log("[arrange] " + text)


def problem(text):
    problems.append(text)
    unreal.log_warning("[arrange] " + text)


def step(name, function, *args):
    """Runs one step. An error is reported and does not stop the other steps."""
    info("--- " + name)
    try:
        return function(*args)
    except Exception as error:  # noqa: BLE001 - every step must report, not stop
        problem(f"{name}: {error}")
        return None


def actors_by_label():
    return {actor.get_actor_label(): actor for actor in actors_api.get_all_level_actors() if actor}


def create_calibration():
    path = f"{CALIBRATION_FOLDER}/{CALIBRATION_NAME}"
    if assets.does_asset_exist(path):
        asset = assets.load_asset(path)
    else:
        factory = unreal.DataAssetFactory()
        factory.set_editor_property("data_asset_class", unreal.SpatialCalibration)
        asset = unreal.AssetToolsHelpers.get_asset_tools().create_asset(
            CALIBRATION_NAME, CALIBRATION_FOLDER, unreal.SpatialCalibration, factory
        )
    if not asset:
        raise RuntimeError("the asset could not be created")
    asset.import_from_json()
    info("import: " + str(asset.get_editor_property("import_status")))
    if asset.get_editor_property("image_width") <= 0:
        problem("The calibration has no values. Is Calibration/spatial_calibration.json in the project folder?")
    assets.save_loaded_asset(asset)
    return asset


def assign_calibration(actors, asset):
    actor = actors["DepthReprojectionActor"]
    if asset:
        actor.set_editor_property("calibration", asset)
    actor.set_editor_property("tracked_camera", actors["BP_TRackedCamera"])
    info("calibration and tracked camera assigned")


def sort_layers(actors):
    for label, (leave, join) in LAYERS.items():
        actor = actors.get(label)
        if not actor:
            problem(f"actor {label} not found")
            continue
        for layer in leave:
            layers_api.remove_actor_from_layer(actor, layer)
        for layer in join:
            layers_api.add_actor_to_layer(actor, layer)
        info(f"{label}: {', '.join(join)}")


def empty_show_only_lists(actors):
    for label in CG_CAPTURES:
        component = actors[label].get_component_by_class(unreal.SceneCaptureComponent2D)
        component.set_editor_property("show_only_actors", [])
        info(f"{label}: list emptied, filled from the layer at the start of play")


def remove_unused_actors(actors):
    for label in UNUSED_ACTORS:
        if label in actors:
            actors_api.destroy_actor(actors.pop(label))
            info(f"{label} removed")


def sort_folders(actors):
    target = {label: folder for folder, labels in FOLDERS.items() for label in labels}
    for label, actor in actors.items():
        folder = str(actor.get_folder_path())
        new = folder
        if label in target:
            new = target[label]
        elif AR_LAYER in [str(layer) for layer in actor.get_editor_property("layers")]:
            new = AR_FOLDER
        else:
            for old_root, new_root in RENAMED_FOLDERS.items():
                if folder == old_root or folder.startswith(old_root + "/"):
                    new = new_root + folder[len(old_root):]
        if new != folder:
            actor.set_folder_path(new)


def move_assets():
    for source, destination in MOVED_ASSETS.items():
        if assets.does_asset_exist(destination) or not assets.does_asset_exist(source):
            continue
        if assets.rename_asset(source, destination):
            info(f"{source} -> {destination}")
        else:
            problem(f"{source} could not be moved")


def main():
    actors = actors_by_label()
    if "DepthReprojectionActor" not in actors:
        unreal.log_error("[arrange] Open the level Main first. Nothing was changed.")
        return
    calibration = step("calibration asset", create_calibration)
    with unreal.ScopedEditorTransaction("Arrange level"):
        step("assign calibration", assign_calibration, actors, calibration)
        step("layers", sort_layers, actors)
        step("show only lists", empty_show_only_lists, actors)
        step("unused actors", remove_unused_actors, actors)
        step("folders", sort_folders, actors)
    step("move assets", move_assets)
    if problems:
        unreal.log_warning(f"[arrange] Done with {len(problems)} problem(s):")
        for text in problems:
            unreal.log_warning("[arrange]   " + text)
    else:
        info("Done without problems. Check the level, then save it.")


main()

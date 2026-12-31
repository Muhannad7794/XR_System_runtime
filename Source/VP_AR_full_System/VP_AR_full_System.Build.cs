// Fill out your copyright notice in the Description page of Project Settings.

using UnrealBuildTool;

public class VP_AR_full_System : ModuleRules
{
	public VP_AR_full_System(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

        PublicDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine", "InputCore", "LiveLinkInterface", "LiveLinkMessageBusFramework", "NNE", "RenderCore", "RHI", "Renderer", "Niagara", "PhysicsCore" });

        // Used by the plate synchronisation: clock offset (ZEDLiveLink) and capture
        // times of the depth stream (NDIIO). The other modules provide headers that
        // the NDI receiver includes.
        PrivateDependencyModuleNames.AddRange(new string[] {
            "ZEDLiveLink", "NDIIO",
            "Media", "MediaAssets", "MediaIOCore", "MediaUtils", "TimeManagement",
            "AudioMixer", "AudioExtensions"
        });

        // Json: import of the calibration file. CinematicCamera: focal length of the
        // tracked camera.
        PrivateDependencyModuleNames.AddRange(new string[] { "Json", "CinematicCamera" });

        // Lighting system: download of the measured lighting (HTTP) and decoding of
        // the sky map (ImageWrapper, ImageCore).
        PrivateDependencyModuleNames.AddRange(new string[] { "HTTP", "ImageWrapper", "ImageCore" });

        // Smoothing of the camera pose of the CG layer.
        PrivateDependencyModuleNames.Add("AdaptiveTracking");

		// Uncomment if you are using Slate UI
		// PrivateDependencyModuleNames.AddRange(new string[] { "Slate", "SlateCore" });
		
		// Uncomment if you are using online features
		// PrivateDependencyModuleNames.Add("OnlineSubsystem");

		// To include OnlineSubsystemSteam, add it to the plugins section in your uproject file with the Enabled attribute set to true
	}
}

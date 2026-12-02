use lume_glasses::{DisplayProfile, Glasses, StereoLayout};
use lume_pose::{LumePoseSample, PoseError, PoseProvider};

const PROFILE: &str = "\
panel_width = 800
panel_height = 480
refresh_hz = 59.94
horizontal_fov_deg = 50
vertical_fov_deg = 30
stereo_layout = sbs_full
";

struct ReplayPose(u32);

impl PoseProvider for ReplayPose {
    fn latest_pose(&mut self) -> Result<LumePoseSample, PoseError> {
        Ok(LumePoseSample::identity(1, 1000))
    }

    fn predicted_pose(&mut self, target_ns: u64) -> Result<LumePoseSample, PoseError> {
        let mut sample = self.latest_pose()?;
        sample.seq = 2;
        sample.predicted_for_ns = target_ns;
        Ok(sample)
    }

    fn recenter(&mut self) -> Result<(), PoseError> {
        Ok(())
    }

    fn nominal_rate_hz(&self) -> u32 {
        self.0
    }
}

#[test]
fn attaches_an_external_profile_and_contract_two_provider() {
    let profile = DisplayProfile::read(PROFILE.as_bytes()).unwrap();
    assert_eq!(profile.panel_width, 800);
    assert_eq!(profile.panel_height, 480);
    assert_eq!(profile.refresh_hz, 59.94);
    assert_eq!(profile.horizontal_fov_deg, 50.0);
    assert_eq!(profile.vertical_fov_deg, 30.0);
    assert_eq!(profile.stereo_layout, StereoLayout::SideBySideFull);

    let mut provider = ReplayPose(200);
    let mut glasses = Glasses::attach(profile, &mut provider as &mut dyn PoseProvider).unwrap();
    assert_eq!(glasses.profile(), &profile);
    let predicted = glasses.pose_provider().predicted_pose(8000).unwrap();
    assert_eq!(predicted.predicted_for_ns, 8000);
    assert_eq!(predicted.seq, 2);

    let provider: Box<dyn PoseProvider> = Box::new(ReplayPose(500));
    let mut owned = Glasses::attach(profile, provider).unwrap();
    assert_eq!(owned.pose_provider().nominal_rate_hz(), 500);
    assert_eq!(owned.pose_provider().predicted_pose(8000).unwrap().seq, 2);

    let mut slow_provider = ReplayPose(199);
    assert!(matches!(
        Glasses::attach(profile, &mut slow_provider),
        Err(PoseError::InvalidConfig)
    ));
}

#[test]
fn rejects_invalid_or_unbounded_profiles() {
    let invalid = [
        PROFILE.replace("800", "0"),
        PROFILE.replace("800", "801"),
        PROFILE.replace("59.94", "NaN"),
        PROFILE.replace("50", "180"),
        PROFILE.replace("sbs_full", "other"),
        PROFILE.replace("panel_height = 480\n", ""),
        format!("{PROFILE}panel_width = 802\n"),
        format!("{PROFILE}unknown = 1\n"),
        format!("{PROFILE}{}", "#".repeat(4096)),
    ];
    for text in invalid {
        assert!(
            DisplayProfile::read(text.as_bytes()).is_err(),
            "accepted invalid profile of {} bytes",
            text.len()
        );
    }
}

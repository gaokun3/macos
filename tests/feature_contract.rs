// Focused checks for the non-presenting A690 path. No driver properties are modified at runtime.
#[test]
fn a690_optional_storage_and_absent_calibration() {
    let mut dev = at_the_floor();
    dev.features.vulkan12.storage_buffer8_bit_access = vk::FALSE;
    dev.extensions
        .retain(|n| n.as_c_str() != ash::ext::calibrated_timestamps::NAME);
    dev.time_domains.clear();
    let c = crate::floor::decide_for(&dev, false).unwrap();
    assert_eq!(c.features.vulkan12.storage_buffer8_bit_access, vk::FALSE);
    assert!(
        !c.extensions
            .contains(&ash::ext::calibrated_timestamps::NAME)
    );
    assert!(crate::floor::decide_for(&dev, true).is_err());
}
#[test]
fn a690_partial_clock_domains_do_not_enable_calibration() {
    let mut dev = at_the_floor();
    dev.time_domains = vec![vk::TimeDomainKHR::DEVICE];
    let c = crate::floor::decide_for(&dev, false).unwrap();
    assert!(
        !c.extensions
            .contains(&ash::ext::calibrated_timestamps::NAME)
    );
    dev.time_domains = TIME_DOMAINS.to_vec();
    let c = crate::floor::decide_for(&dev, false).unwrap();
    assert!(
        c.extensions
            .contains(&ash::ext::calibrated_timestamps::NAME)
    );
}
#[test]
fn a690_missing_required_feature_is_still_rejected() {
    let mut dev = at_the_floor();
    dev.features.vulkan12.buffer_device_address = vk::FALSE;
    assert!(crate::floor::decide_for(&dev, false).is_err());
}
#[test]
fn a690_storage_unmodified_if_available() {
    let mut dev = at_the_floor();
    dev.features.vulkan12.storage_buffer8_bit_access = vk::TRUE;
    let c = crate::floor::decide_for(&dev, false).unwrap();
    assert_eq!(c.features.vulkan12.storage_buffer8_bit_access, vk::TRUE);
}

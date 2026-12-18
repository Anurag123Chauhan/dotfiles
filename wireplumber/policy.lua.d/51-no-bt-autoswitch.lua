-- XM5 is music-only: never auto-switch Bluetooth to headset/HFP profile
-- on Communication streams. Mic duties belong to the internal mic.
if bluetooth_policy and bluetooth_policy.policy then
  bluetooth_policy.policy["media-role.use-headset-profile"] = false
end

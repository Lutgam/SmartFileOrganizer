void Player::StartDash(float dirX) {
    if (dashCooldown_ > 0.0f) return;
    velocity_.x = dirX * dashSpeed_;
    isDashing_ = true;
    dashTimer_ = 0.18f;
    dashCooldown_ = 1.2f;
}
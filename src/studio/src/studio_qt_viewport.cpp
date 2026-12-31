#include "studio_qt_window.hpp"

#include <QApplication>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QKeyEvent>
#include <QMenu>
#include <QMimeData>
#include <QMouseEvent>
#include <QOpenGLContext>
#include <QSurfaceFormat>
#include <QToolTip>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>
#include <cstdio>

#include <GL/gl.h>

namespace {
constexpr float kFovDeg = 60.0f;
constexpr float kDegToRad = 0.017453292519943295f;
constexpr float kRadToDeg = 57.29577951308232f;

float pointSegmentDistance(const QPointF& p, const QPointF& a, const QPointF& b) {
    const QPointF ab = b - a;
    const float len2 = static_cast<float>(ab.x() * ab.x() + ab.y() * ab.y());
    if (len2 < 1e-6f) return static_cast<float>(std::hypot(p.x() - a.x(), p.y() - a.y()));
    float t = static_cast<float>(((p.x() - a.x()) * ab.x() + (p.y() - a.y()) * ab.y()) / len2);
    t = std::clamp(t, 0.0f, 1.0f);
    const QPointF q(a.x() + ab.x() * t, a.y() + ab.y() * t);
    return static_cast<float>(std::hypot(p.x() - q.x(), p.y() - q.y()));
}

crumblt::math::Vec3 axisUnit(int i) {
    if (i == 0) return {1.0f, 0.0f, 0.0f};
    if (i == 1) return {0.0f, 1.0f, 0.0f};
    return {0.0f, 0.0f, 1.0f};
}

crumblt::math::Quat axisAngle(const crumblt::math::Vec3& axis, float degrees) {
    const float half = degrees * kDegToRad * 0.5f;
    const float s = std::sin(half);
    return crumblt::math::Quat(axis.x * s, axis.y * s, axis.z * s, std::cos(half));
}
} // namespace

ViewportWidget::ViewportWidget(StudioWindow* owner, QWidget* parent)
    : QOpenGLWidget(parent), owner_(owner) {
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    setAcceptDrops(true);
    setMinimumSize(360, 240);
    setObjectName(QStringLiteral("viewport"));
}

void ViewportWidget::initializeGL() {
    gl_ready_ = true;
    const QSurfaceFormat fmt = context() ? context()->format() : QSurfaceFormat();
    std::fprintf(stderr, "[Studio/Qt] GL context ready: %d.%d %s\n", fmt.majorVersion(), fmt.minorVersion(),
                 fmt.profile() == QSurfaceFormat::CompatibilityProfile ? "compatibility" : "other");
}

void ViewportWidget::resizeGL(int w, int h) {
    (void)w; (void)h;
    // resizeGL is only a notification; QOpenGLWidget resets the FBO and the
    // next paintGL passes the exact device-pixel size to render_scene_3d.
}

void ViewportWidget::paintGL() {
    if (!owner_ || width() <= 0 || height() <= 0) return;
    glViewport(0, 0, width(), height());
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.047f, 0.047f, 0.055f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    const qreal dpr = devicePixelRatioF();
    const int fw = std::max(1, static_cast<int>(std::lround(width() * dpr)));
    const int fh = std::max(1, static_cast<int>(std::lround(height() * dpr)));
    const bool playing = owner_->session.is_playing.load();
    // Play Mode uses third-person orbit like the standalone client:
    // camera.pos stays the player capsule center (physics/network pivot) and
    // camera.target - camera.pos is the view look direction. Draw from a
    // derived camera placed behind the player and keep the player visible.
    Camera view_camera = owner_->camera;
    if (playing) {
        crumblt::math::Vec3 look = owner_->camera.target - owner_->camera.pos;
        if (look.length() > 1e-5f) look = look * (1.0f / look.length());
        else look = crumblt::math::Vec3(0.0f, 0.0f, -1.0f);
        constexpr float kPlayOrbitDistance = 10.0f;
        // Orbit around the displayed (smoothed) player position so the camera
        // follows exactly what the local avatar draws; camera.pos itself stays
        // the predicted physics/network pivot.
        const crumblt::math::Vec3 pivot = owner_->session.play_render_pos_init
            ? owner_->session.play_render_pos : owner_->camera.pos;
        view_camera.target = pivot;
        view_camera.pos = pivot - look * kPlayOrbitDistance;
    }
    crumblt::studio_play::render_scene_3d(
        owner_->registry, owner_->assets, view_camera,
        fw, fh, 0, 0, fw, fh,
        false, owner_->session.my_avatar_id,
        owner_->selected_entity, owner_->hovered_entity,
        &owner_->session, &owner_->project);
    drawGizmo();
}

bool ViewportWidget::projectPoint(const crumblt::math::Vec3& world, QPointF& out) const {
    if (!owner_ || width() <= 0 || height() <= 0) return false;
    const StudioWindow& w = *owner_;
    const Mat4 view = crumblt::studio_render::mat4_look_at(
        w.camera.pos, w.camera.target, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
    const Mat4 proj = crumblt::studio_render::mat4_perspective(
        kFovDeg, static_cast<float>(width()) / static_cast<float>(height()), 0.1f, 1000.0f);
    float m[16];
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += proj.m[k * 4 + r] * view.m[c * 4 + k];
            m[c * 4 + r] = sum;
        }
    }
    const float x = world.x, y = world.y, z = world.z;
    const float cx = m[0] * x + m[4] * y + m[8] * z + m[12];
    const float cy = m[1] * x + m[5] * y + m[9] * z + m[13];
    const float cw = m[3] * x + m[7] * y + m[11] * z + m[15];
    if (cw <= 1e-5f) return false;
    const float ndc_x = cx / cw;
    const float ndc_y = cy / cw;
    out = QPointF((ndc_x * 0.5f + 0.5f) * width(), (1.0f - (ndc_y * 0.5f + 0.5f)) * height());
    return true;
}

void ViewportWidget::gizmoWorldAxes(crumblt::math::Vec3 axes[3], crumblt::math::Vec3& origin, float& pixelLen) const {
    origin = {0.0f, 0.0f, 0.0f};
    pixelLen = 84.0f;
    for (int i = 0; i < 3; ++i) axes[i] = axisUnit(i);
    if (!owner_) return;
    const entt::entity e = owner_->selected_entity;
    if (e == entt::null || !owner_->registry.valid(e)) return;
    const auto* tf = owner_->registry.try_get<crumblt::ecs::Transform>(e);
    if (!tf) return;
    origin = tf->position;
    if (owner_->gizmo.mode == ImGuizmo::LOCAL) {
        for (int i = 0; i < 3; ++i) {
            axes[i] = crumblt::studio_scene::rotate_by_quat(tf->rotation, axisUnit(i)).normalized();
        }
    }
}

float ViewportWidget::gizmoHandleSizePx() const {
    if (!owner_ || width() <= 0 || height() <= 0) return 84.0f;
    crumblt::math::Vec3 axes[3];
    crumblt::math::Vec3 origin;
    float px = 84.0f;
    gizmoWorldAxes(axes, origin, px);
    return px;
}

float ViewportWidget::ringDistance(const QPointF& pos, const crumblt::math::Vec3& origin,
                                   const crumblt::math::Vec3& axis, float worldLen) const {
    crumblt::math::Vec3 ref = std::fabs(axis.y) > 0.9f ? crumblt::math::Vec3(1.0f, 0.0f, 0.0f)
                                                       : crumblt::math::Vec3(0.0f, 1.0f, 0.0f);
    crumblt::math::Vec3 u = crumblt::studio_scene::cross3(axis, ref).normalized();
    const crumblt::math::Vec3 v = crumblt::studio_scene::cross3(axis, u).normalized();
    constexpr int kSegments = 56;
    float best = 1e9f;
    QPointF prev;
    bool have_prev = false;
    for (int i = 0; i <= kSegments; ++i) {
        const float a = (static_cast<float>(i) / kSegments) * 6.28318530718f;
        const crumblt::math::Vec3 p = origin + u * (std::cos(a) * worldLen) + v * (std::sin(a) * worldLen);
        QPointF sp;
        if (!projectPoint(p, sp)) { have_prev = false; continue; }
        if (have_prev) best = std::min(best, pointSegmentDistance(pos, prev, sp));
        prev = sp;
        have_prev = true;
    }
    return best;
}

int ViewportWidget::hitTestGizmo(const QPointF& pos) const {
    if (!owner_ || owner_->session.is_playing.load() || !owner_->gizmo.enabled) return -1;
    const entt::entity e = owner_->selected_entity;
    if (e == entt::null || !owner_->registry.valid(e) || !owner_->registry.try_get<crumblt::ecs::Transform>(e)) return -1;
    crumblt::math::Vec3 axes[3];
    crumblt::math::Vec3 origin;
    float px = 84.0f;
    gizmoWorldAxes(axes, origin, px);
    const float dist_to_origin = (owner_->camera.pos - origin).length();
    const float world_len = std::max(0.15f, dist_to_origin * 0.13f);
    if (owner_->gizmo.operation == ImGuizmo::ROTATE) {
        int best_axis = -1;
        float best = 9.0f;
        for (int i = 0; i < 3; ++i) {
            const float d = ringDistance(pos, origin, axes[i], world_len);
            if (d < best) { best = d; best_axis = i; }
        }
        return best_axis;
    }
    QPointF o;
    if (!projectPoint(origin, o)) return -1;
    int best_axis = -1;
    float best = 10.0f;
    for (int i = 0; i < 3; ++i) {
        QPointF tip;
        if (!projectPoint(origin + axes[i] * world_len, tip)) continue;
        const float d = pointSegmentDistance(pos, o, tip);
        if (d < best) { best = d; best_axis = i; }
    }
    return best_axis;
}

void ViewportWidget::drawGizmo() {
    if (!owner_ || owner_->session.is_playing.load() || !owner_->gizmo.enabled) return;
    const entt::entity e = owner_->selected_entity;
    if (e == entt::null || !owner_->registry.valid(e) || !owner_->registry.try_get<crumblt::ecs::Transform>(e)) return;

    crumblt::math::Vec3 axes[3];
    crumblt::math::Vec3 origin;
    float dummy_px = 84.0f;
    gizmoWorldAxes(axes, origin, dummy_px);
    const float dist_to_origin = (owner_->camera.pos - origin).length();
    const float world_len = std::max(0.15f, dist_to_origin * 0.13f);

    glPushAttrib(GL_ENABLE_BIT | GL_DEPTH_BUFFER_BIT | GL_LINE_BIT | GL_CURRENT_BIT | GL_COLOR_BUFFER_BIT | GL_TEXTURE_BIT | GL_LIGHTING_BIT);
    glViewport(0, 0, width(), height());
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_LIGHTING);
    glDisable(GL_FOG);
    glDisable(GL_CULL_FACE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    const Mat4 proj = crumblt::studio_render::mat4_perspective(
        kFovDeg, static_cast<float>(width()) / static_cast<float>(height()), 0.1f, 1000.0f);
    const Mat4 view = crumblt::studio_render::mat4_look_at(
        owner_->camera.pos, owner_->camera.target, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
    glMatrixMode(GL_PROJECTION);
    glLoadMatrixf(proj.m);
    glMatrixMode(GL_MODELVIEW);
    glLoadMatrixf(view.m);

    const float colors[3][3] = {{0.92f, 0.29f, 0.33f}, {0.37f, 0.84f, 0.45f}, {0.33f, 0.58f, 0.98f}};
    const float hot[3] = {1.0f, 0.78f, 0.28f};
    const bool rotating = owner_->gizmo.operation == ImGuizmo::ROTATE;
    const bool scaling = owner_->gizmo.operation == ImGuizmo::SCALE;
    glLineWidth(3.0f);
    for (int i = 0; i < 3; ++i) {
        const bool active = (drag_axis_ == i || (drag_ == DragMode::None && hover_axis_ == i));
        const float* c = active ? hot : colors[i];
        glColor4f(c[0], c[1], c[2], 1.0f);
        if (rotating) {
            crumblt::math::Vec3 ref = std::fabs(axes[i].y) > 0.9f ? crumblt::math::Vec3(1.0f, 0.0f, 0.0f)
                                                                   : crumblt::math::Vec3(0.0f, 1.0f, 0.0f);
            const crumblt::math::Vec3 u = crumblt::studio_scene::cross3(axes[i], ref).normalized();
            const crumblt::math::Vec3 v = crumblt::studio_scene::cross3(axes[i], u).normalized();
            glBegin(GL_LINE_LOOP);
            for (int s = 0; s < 56; ++s) {
                const float a = (static_cast<float>(s) / 56.0f) * 6.28318530718f;
                const crumblt::math::Vec3 p = origin + u * (std::cos(a) * world_len) + v * (std::sin(a) * world_len);
                glVertex3f(p.x, p.y, p.z);
            }
            glEnd();
            continue;
        }
        const crumblt::math::Vec3 tip = origin + axes[i] * world_len;
        glBegin(GL_LINES);
        glVertex3f(origin.x, origin.y, origin.z);
        glVertex3f(tip.x, tip.y, tip.z);
        glEnd();
        // Arrow head / scale block at the tip.
        crumblt::math::Vec3 ref = std::fabs(axes[i].y) > 0.9f ? crumblt::math::Vec3(1.0f, 0.0f, 0.0f)
                                                               : crumblt::math::Vec3(0.0f, 1.0f, 0.0f);
        const crumblt::math::Vec3 u = crumblt::studio_scene::cross3(axes[i], ref).normalized();
        const crumblt::math::Vec3 v = crumblt::studio_scene::cross3(axes[i], u).normalized();
        if (scaling) {
            const float h = world_len * 0.045f;
            const crumblt::math::Vec3 p0 = tip + u * h + v * h;
            const crumblt::math::Vec3 p1 = tip + u * h - v * h;
            const crumblt::math::Vec3 p2 = tip - u * h - v * h;
            const crumblt::math::Vec3 p3 = tip - u * h + v * h;
            glBegin(GL_QUADS);
            glVertex3f(p0.x, p0.y, p0.z); glVertex3f(p1.x, p1.y, p1.z);
            glVertex3f(p2.x, p2.y, p2.z); glVertex3f(p3.x, p3.y, p3.z);
            glEnd();
        } else {
            const crumblt::math::Vec3 base = origin + axes[i] * (world_len * 0.84f);
            const float h = world_len * 0.055f;
            glBegin(GL_TRIANGLES);
            glVertex3f(tip.x, tip.y, tip.z);
            glVertex3f(base.x + u.x * h, base.y + u.y * h, base.z + u.z * h);
            glVertex3f(base.x - u.x * h, base.y - u.y * h, base.z - u.z * h);
            glVertex3f(tip.x, tip.y, tip.z);
            glVertex3f(base.x + v.x * h, base.y + v.y * h, base.z + v.z * h);
            glVertex3f(base.x - v.x * h, base.y - v.y * h, base.z - v.z * h);
            glEnd();
        }
    }
    glPointSize(7.0f);
    glColor4f(0.95f, 0.95f, 0.97f, 1.0f);
    glBegin(GL_POINTS);
    glVertex3f(origin.x, origin.y, origin.z);
    glEnd();
    glLineWidth(1.0f);
    glPopAttrib();
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
}

void ViewportWidget::beginGizmoDrag(int axis, DragMode mode, const QPointF& pos) {
    if (!owner_) return;
    const auto* tf = owner_->registry.try_get<crumblt::ecs::Transform>(owner_->selected_entity);
    if (!tf) return;
    crumblt::math::Vec3 axes[3];
    crumblt::math::Vec3 origin;
    float px = 84.0f;
    gizmoWorldAxes(axes, origin, px);
    drag_start_pos_ = tf->position;
    drag_start_rot_ = tf->rotation;
    drag_start_scale_ = tf->scale;
    drag_start_mouse_ = pos;
    drag_axis_ = axis;
    gizmo_axis_index_ = axis;
    drag_axis_world_ = axes[axis];
    drag_axis_len_ = std::max(0.15f, (owner_->camera.pos - origin).length() * 0.13f);
    projectPoint(origin, drag_axis_screen_origin_);
    projectPoint(origin + drag_axis_world_ * drag_axis_len_, drag_axis_screen_tip_);
    drag_ = mode;
    grabMouse();
    setCursor(Qt::SizeAllCursor);
    update();
}

void ViewportWidget::updateGizmoDrag(const QPointF& pos) {
    if (!owner_) return;
    auto* tf = owner_->registry.try_get<crumblt::ecs::Transform>(owner_->selected_entity);
    if (!tf) return;
    const bool snap = owner_->gizmo.snap || (QApplication::keyboardModifiers() & Qt::ControlModifier);
    const QPointF delta = pos - drag_start_mouse_;
    QPointF dir = drag_axis_screen_tip_ - drag_axis_screen_origin_;
    const float dir_len = static_cast<float>(std::hypot(dir.x(), dir.y()));
    if (dir_len < 1e-4f) return;
    dir /= dir_len;
    const float along = static_cast<float>(delta.x() * dir.x() + delta.y() * dir.y());

    if (drag_ == DragMode::GizmoTranslate) {
        float units = along * (drag_axis_len_ / dir_len);
        if (snap) units = std::round(units / 0.5f) * 0.5f;
        tf->position = drag_start_pos_ + drag_axis_world_ * units;
    } else if (drag_ == DragMode::GizmoScale) {
        float factor = 1.0f + along / dir_len;
        if (snap) factor = 1.0f + std::round((factor - 1.0f) / 0.1f) * 0.1f;
        factor = std::max(0.01f, factor);
        float* comp = gizmo_axis_index_ == 0 ? &tf->scale.x : (gizmo_axis_index_ == 1 ? &tf->scale.y : &tf->scale.z);
        const float base = gizmo_axis_index_ == 0 ? drag_start_scale_.x : (gizmo_axis_index_ == 1 ? drag_start_scale_.y : drag_start_scale_.z);
        *comp = std::max(0.01f, base * factor);
    } else if (drag_ == DragMode::GizmoRotate) {
        // Horizontal drag rotates around the chosen axis; 0.6 degrees per pixel.
        float degrees = static_cast<float>(delta.x() - delta.y() * 0.35) * 0.6f;
        if (snap) degrees = std::round(degrees / 15.0f) * 15.0f;
        const crumblt::math::Quat dq = axisAngle(drag_axis_world_, degrees);
        tf->rotation = owner_->gizmo.mode == ImGuizmo::LOCAL
            ? crumblt::math::quat_multiply(drag_start_rot_, dq)
            : crumblt::math::quat_multiply(dq, drag_start_rot_);
    }
    owner_->project.dirty = true;
    update();
}

void ViewportWidget::endCameraDrag() {
    drag_ = DragMode::None;
    drag_axis_ = -1;
    releaseMouse();
    unsetCursor();
}

void ViewportWidget::mousePressEvent(QMouseEvent* event) {
    setFocus(Qt::MouseFocusReason);
    const QPointF pos = event->position();
    last_mouse_ = pos;
    mouse_tracking_valid_ = true;
    if (owner_->session.is_playing.load()) {
        // M5: Play Mode pointer input goes to PlayerGui. Coordinates are
        // device pixels to match the render viewport.
        const qreal dpr = devicePixelRatioF();
        int button = 1;
        if (event->button() == Qt::RightButton) button = 2;
        else if (event->button() == Qt::MiddleButton) button = 3;
        crumblt::studio_play::play_gui_pointer_down(
            owner_->session, button, static_cast<float>(pos.x() * dpr), static_cast<float>(pos.y() * dpr));
        // Right-drag also orbits the Play camera (third person), while the
        // pointer event is still forwarded to PlayerGui above.
        if (event->button() == Qt::RightButton) {
            drag_ = DragMode::FreeLook;
            last_mouse_ = pos;
            mouse_tracking_valid_ = true;
            grabMouse();
            setCursor(Qt::BlankCursor);
            update();
        }
        event->accept();
        return;
    }
    if (event->button() == Qt::LeftButton) {
        if (!owner_->session.is_playing.load()) {
            const int axis = hitTestGizmo(pos);
            if (axis >= 0) {
                const DragMode mode = owner_->gizmo.operation == ImGuizmo::ROTATE ? DragMode::GizmoRotate
                    : (owner_->gizmo.operation == ImGuizmo::SCALE ? DragMode::GizmoScale : DragMode::GizmoTranslate);
                beginGizmoDrag(axis, mode, pos);
                event->accept();
                return;
            }
            const entt::entity picked = pickAt(pos);
            owner_->selectEntity(picked, true);
        }
    } else if (event->button() == Qt::RightButton) {
        drag_ = DragMode::FreeLook;
        grabMouse();
        setCursor(Qt::BlankCursor);
    } else if (event->button() == Qt::MiddleButton) {
        drag_ = DragMode::Pan;
        grabMouse();
        setCursor(Qt::ClosedHandCursor);
    }
    event->accept();
}

void ViewportWidget::mouseMoveEvent(QMouseEvent* event) {
    if (!owner_) return;
    const QPointF pos = event->position();
    if (owner_->session.is_playing.load()) {
        const bool looking = drag_ == DragMode::FreeLook;
        if (looking && mouse_tracking_valid_) {
            const QPointF delta = pos - last_mouse_;
            last_mouse_ = pos;
            crumblt::studio_scene::camera_free_look(
                owner_->camera, static_cast<float>(delta.x()), static_cast<float>(delta.y()));
            update();
        } else {
            last_mouse_ = pos;
            mouse_tracking_valid_ = true;
        }
        const qreal dpr = devicePixelRatioF();
        const float gx = static_cast<float>(pos.x() * dpr);
        const float gy = static_cast<float>(pos.y() * dpr);
        const bool over = crumblt::studio_play::play_gui_pointer_move(owner_->session, gx, gy);
        if (looking) setCursor(Qt::BlankCursor);
        else if (over) setCursor(Qt::PointingHandCursor);
        else unsetCursor();
        event->accept();
        return;
    }
    if (drag_ == DragMode::FreeLook || drag_ == DragMode::Pan) {
        const QPointF delta = pos - last_mouse_;
        last_mouse_ = pos;
        if (drag_ == DragMode::FreeLook) {
            crumblt::studio_scene::camera_free_look(owner_->camera, static_cast<float>(delta.x()), static_cast<float>(delta.y()));
        } else {
            const crumblt::math::Vec3 forward = (owner_->camera.target - owner_->camera.pos).normalized();
            crumblt::math::Vec3 right = crumblt::studio_scene::cross3(forward, crumblt::math::Vec3(0.0f, 1.0f, 0.0f));
            if (right.length() < 1e-5f) right = crumblt::math::Vec3(1.0f, 0.0f, 0.0f);
            right = right.normalized();
            const crumblt::math::Vec3 up = crumblt::studio_scene::cross3(right, forward).normalized();
            const float pan_scale = std::max(0.001f, (owner_->camera.target - owner_->camera.pos).length() * 0.0015f);
            const crumblt::math::Vec3 pan_delta =
                right * (-static_cast<float>(delta.x()) * pan_scale) + up * (static_cast<float>(delta.y()) * pan_scale);
            owner_->camera.pos = owner_->camera.pos + pan_delta;
            owner_->camera.target = owner_->camera.target + pan_delta;
        }
        update();
        event->accept();
        return;
    }
    if (drag_ == DragMode::GizmoTranslate || drag_ == DragMode::GizmoRotate || drag_ == DragMode::GizmoScale) {
        const int old_axis = drag_axis_;
        updateGizmoDrag(pos);
        (void)old_axis;
        event->accept();
        return;
    }
    hover_axis_ = hitTestGizmo(pos);
    if (hover_axis_ >= 0) setCursor(Qt::SizeAllCursor);
    else unsetCursor();
    updateHover(pos);
    event->accept();
}

void ViewportWidget::mouseReleaseEvent(QMouseEvent* event) {
    if (!owner_) return;
    if (owner_->session.is_playing.load()) {
        const QPointF pos = event->position();
        const qreal dpr = devicePixelRatioF();
        int button = 1;
        if (event->button() == Qt::RightButton) button = 2;
        else if (event->button() == Qt::MiddleButton) button = 3;
        crumblt::studio_play::play_gui_pointer_up(
            owner_->session, button, static_cast<float>(pos.x() * dpr), static_cast<float>(pos.y() * dpr));
        if (event->button() == Qt::RightButton && drag_ == DragMode::FreeLook) {
            endCameraDrag();
            update();
        }
        event->accept();
        return;
    }
    const bool was_gizmo = drag_ == DragMode::GizmoTranslate || drag_ == DragMode::GizmoRotate || drag_ == DragMode::GizmoScale;
    if (was_gizmo) {
        drag_ = DragMode::None;
        drag_axis_ = -1;
        releaseMouse();
        unsetCursor();
        owner_->afterSceneChanged(false, true);
    } else if (drag_ == DragMode::FreeLook || drag_ == DragMode::Pan) {
        endCameraDrag();
    }
    event->accept();
}

void ViewportWidget::mouseDoubleClickEvent(QMouseEvent* event) {
    if (!owner_ || event->button() != Qt::LeftButton) { QOpenGLWidget::mouseDoubleClickEvent(event); return; }
    if (owner_->session.is_playing.load()) return;
    const entt::entity picked = pickAt(event->position());
    if (picked != entt::null) {
        owner_->selectEntity(picked, true);
        if (crumblt::studio_scene::entity_is_script_only(owner_->registry, picked)) owner_->openScriptEditor(picked);
    }
    event->accept();
}

void ViewportWidget::wheelEvent(QWheelEvent* event) {
    if (!owner_) return;
    if (owner_->session.is_playing.load()) {
        const QPointF pos = event->position();
        const qreal dpr = devicePixelRatioF();
        crumblt::studio_play::play_gui_pointer_wheel(
            owner_->session, static_cast<float>(pos.x() * dpr), static_cast<float>(pos.y() * dpr),
            static_cast<float>(event->angleDelta().y()) / 120.0f);
        event->accept();
        return;
    }
    const float steps = static_cast<float>(event->angleDelta().y()) / 120.0f;
    if (std::fabs(steps) > 1e-4f) {
        const crumblt::math::Vec3 offset = owner_->camera.pos - owner_->camera.target;
        float distance = std::max(0.001f, offset.length());
        distance = std::max(0.5f, std::min(200.0f, distance * std::pow(0.88f, steps)));
        owner_->camera.pos = owner_->camera.target + offset.normalized() * distance;
        update();
    }
    event->accept();
}

void ViewportWidget::keyPressEvent(QKeyEvent* event) {
    if (!owner_) { QOpenGLWidget::keyPressEvent(event); return; }
    if (owner_->session.is_playing.load()) {
        PlaySession& sess = owner_->session;
        const bool captured = crumblt::studio_play::play_gui_keyboard_captured(sess);
        const bool shift = (event->modifiers() & Qt::ShiftModifier) != 0;
        if (event->key() == Qt::Key_Escape && captured) {
            crumblt::studio_play::play_gui_escape(sess);
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_Tab) {
            crumblt::studio_play::play_gui_tab_focus(sess, shift);
            event->accept();
            return;
        }
        if (captured) {
            if (event->key() == Qt::Key_Backspace) {
                crumblt::studio_play::play_gui_backspace(sess);
                event->accept();
                return;
            }
            if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
                crumblt::studio_play::play_gui_submit(sess);
                event->accept();
                return;
            }
            const QString text = event->text();
            if (!text.isEmpty()) {
                const QChar first = text.at(0);
                if (!first.isNull() && first.unicode() >= 32 && first.unicode() != 127) {
                    crumblt::studio_play::play_gui_char(sess, text.toStdString());
                }
            }
            event->accept();
            return;
        }
        keys_.insert(event->key());
        event->accept();
        return;
    }
    keys_.insert(event->key());
    if (!event->isAutoRepeat() && !owner_->session.is_playing.load()) {
        if (event->key() == Qt::Key_1) { owner_->gizmo.operation = ImGuizmo::TRANSLATE; owner_->syncActionStates(); }
        else if (event->key() == Qt::Key_2) { owner_->gizmo.operation = ImGuizmo::ROTATE; owner_->syncActionStates(); }
        else if (event->key() == Qt::Key_3) { owner_->gizmo.operation = ImGuizmo::SCALE; owner_->syncActionStates(); }
        else if (event->key() == Qt::Key_F) { focusSelection(); }
    }
    event->accept();
}

void ViewportWidget::keyReleaseEvent(QKeyEvent* event) {
    if (event->isAutoRepeat()) { event->accept(); return; }
    keys_.remove(event->key());
    event->accept();
}

void ViewportWidget::focusOutEvent(QFocusEvent* event) {
    keys_.clear();
    QOpenGLWidget::focusOutEvent(event);
}

void ViewportWidget::focusSelection() {
    if (!owner_) return;
    const auto* tf = owner_->registry.try_get<crumblt::ecs::Transform>(owner_->selected_entity);
    if (!tf) return;
    const crumblt::math::Vec3 offset = owner_->camera.pos - owner_->camera.target;
    owner_->camera.target = tf->position;
    owner_->camera.pos = tf->position + offset;
    update();
}

entt::entity ViewportWidget::pickAt(const QPointF& pos) {
    if (!owner_) return entt::null;
    owner_->viewport_rect.x = 0.0f;
    owner_->viewport_rect.y = 0.0f;
    owner_->viewport_rect.width = static_cast<float>(width());
    owner_->viewport_rect.height = static_cast<float>(height());
    owner_->viewport_rect.valid = width() > 0 && height() > 0;
    const entt::entity e = crumblt::studio_scene::pick_entity_under_mouse(
        owner_->registry, owner_->assets, owner_->camera, owner_->viewport_rect,
        ImVec2(static_cast<float>(pos.x()), static_cast<float>(pos.y())));
    return e;
}

void ViewportWidget::updateHover(const QPointF& pos) {
    if (!owner_) return;
    entt::entity e = entt::null;
    if (!owner_->session.is_playing.load()) {
        e = pickAt(pos);
        // entt::null is 0xFFFFFFFF; entity ids in normal rooms are far below it.
    }
    if (e != owner_->hovered_entity) {
        owner_->hovered_entity = e;
        update();
    }
}

void ViewportWidget::dragEnterEvent(QDragEnterEvent* event) {
    if (event->mimeData()->hasFormat(QStringLiteral("application/x-crumblt-asset"))) event->acceptProposedAction();
    else event->ignore();
}

void ViewportWidget::dragMoveEvent(QDragMoveEvent* event) {
    if (event->mimeData()->hasFormat(QStringLiteral("application/x-crumblt-asset"))) event->acceptProposedAction();
    else event->ignore();
}

void ViewportWidget::dropEvent(QDropEvent* event) {
    if (!owner_ || !event->mimeData()->hasFormat(QStringLiteral("application/x-crumblt-asset"))) { event->ignore(); return; }
    if (owner_->session.is_playing.load()) { event->ignore(); return; }
    const QString payload = QString::fromUtf8(event->mimeData()->data(QStringLiteral("application/x-crumblt-asset")));
    const int nl = payload.indexOf(QLatin1Char('\n'));
    const QString kind = nl >= 0 ? payload.left(nl) : QString();
    const std::string path = (nl >= 0 ? payload.mid(nl + 1) : payload).toStdString();
    const QPointF pos = event->position();
    owner_->viewport_rect.x = 0.0f;
    owner_->viewport_rect.y = 0.0f;
    owner_->viewport_rect.width = static_cast<float>(width());
    owner_->viewport_rect.height = static_cast<float>(height());
    owner_->viewport_rect.valid = width() > 0 && height() > 0;
    if (kind == QLatin1String("model")) {
        const crumblt::math::Vec3 ground = crumblt::studio_scene::viewport_ground_point(
            owner_->camera, owner_->viewport_rect,
            ImVec2(static_cast<float>(pos.x()), static_cast<float>(pos.y())), 0.0f);
        crumblt::studio_project::place_model_entity(owner_->registry, owner_->assets, path, ground, owner_->project, owner_->selected_entity);
        owner_->afterSceneChanged(true);
    } else if (kind == QLatin1String("texture")) {
        const entt::entity target = owner_->hovered_entity != entt::null ? owner_->hovered_entity : owner_->selected_entity;
        crumblt::studio_project::assign_texture_to_entity(owner_->registry, target, path, owner_->project);
        owner_->afterSceneChanged(false);
    }
    event->acceptProposedAction();
}

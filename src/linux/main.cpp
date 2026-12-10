#include <gtk/gtk.h>
#include <gdk/gdkwayland.h>
#include <glib-unix.h>
#include <json-glib/json-glib.h>
#include <webkit2/webkit2.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>
#include <gst/video/videooverlay.h>
#define GST_USE_UNSTABLE_API
#include <gst/wayland/gstwlcontext.h>
#include <wayland-client.h>
#include "content-type-client.h"
#ifdef NITLINK_WAYLAND_TEARING
#include "tearing-control-client.h"
#endif

#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr char appId[] = "io.github.nitlink_dev.NitLink";
constexpr char automaticAudio[] = "@automatic";
constexpr char menuUri[] = "nitlink://settings/nitlink-menu.html";
constexpr int settingsWidth = 420;
constexpr struct {
    const char* label;
    double ratio;
} aspectPresets[] = {
    {"Auto", 0}, {"4:3", 4.0 / 3}, {"16:9", 16.0 / 9},
    {"16:10", 16.0 / 10}, {"21:9", 21.0 / 9}, {"Stretch", -1},
};
constexpr std::string_view languages[] = {
    "system", "en-US", "de-DE", "ko-KR", "tr-TR", "zh-CN", "zh-TW",
};
constexpr const char* noSignalFits[] = {"contain", "cover", "stretch"};

#if G_BYTE_ORDER == G_LITTLE_ENDIAN
#define CAIRO_VIDEO_FORMAT "BGRx"
#else
#define CAIRO_VIDEO_FORMAT "xRGB"
#endif

// Skip stale raw or MJPEG frames before doing decode and color conversion.
constexpr char latestCaptureFrame[] =
    " ! queue leaky=downstream max-size-buffers=1 max-size-bytes=0 max-size-time=0";
// A slow repaint can also skip frames that have already been converted.
constexpr char videoOutput[] =
    " ! videoconvert ! video/x-raw,format=" CAIRO_VIDEO_FORMAT
    " ! appsink name=preview max-buffers=1 drop=true sync=false enable-last-sample=false";
constexpr std::string_view pacingModes[] = {"latest", "captured", "unique"};

void configureVideoTiming(GstElement* sink, bool lowLatency, guint64 clockedDeadline)
{
    g_object_set(sink, "sync", !lowLatency,
        "processing-deadline", lowLatency ? guint64{0} : clockedDeadline, nullptr);
}

struct Mode {
    const char* label;
    const char* caps;
};
constexpr Mode modes[] = {
    {"Automatic", ""},
    {"720p at 60 fps", "width=1280,height=720,framerate=60/1"},
    {"1080p at 30 fps", "width=1920,height=1080,framerate=30/1"},
    {"1080p at 60 fps", "width=1920,height=1080,framerate=60/1"},
    {"1440p at 60 fps", "width=2560,height=1440,framerate=60/1"},
    {"2160p at 60 fps", "width=3840,height=2160,framerate=60/1"},
    {"1080p at 120 fps", "width=1920,height=1080,framerate=120/1"},
    {"2160p at 30 fps", "width=3840,height=2160,framerate=30/1"},
};

struct GstUnref {
    void operator()(GstObject* object) const { gst_object_unref(object); }
    void operator()(GstElement* object) const { gst_object_unref(object); }
    void operator()(GstSample* sample) const { gst_sample_unref(sample); }
    void operator()(GstMessage* message) const { gst_message_unref(message); }
    void operator()(GstBus* bus) const { gst_object_unref(bus); }
};
template<class T>
using GstPtr = std::unique_ptr<T, GstUnref>;
using Text = std::unique_ptr<char, decltype(&g_free)>;

struct Pipeline {
    GstPtr<GstElement> element;

    ~Pipeline() { stop(); }

    void stop()
    {
        if (element) {
            gst_element_set_state(element.get(), GST_STATE_NULL);
            element.reset();
        }
    }

    std::string build(const std::string& description)
    {
        GError* error = nullptr;
        element.reset(gst_parse_launch(description.c_str(), &error));
        if (error) {
            std::string message = error->message;
            g_error_free(error);
            stop();
            return message;
        }
        return element ? "" : "Could not create the GStreamer pipeline.";
    }

    GstPtr<GstElement> child(const char* name) const
    {
        return GstPtr<GstElement>(gst_bin_get_by_name(GST_BIN(element.get()), name));
    }

    bool play() const
    {
        return gst_element_set_state(element.get(), GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE;
    }

    std::string failure() const
    {
        if (!element)
            return {};
        GstPtr<GstBus> bus(gst_element_get_bus(element.get()));
        while (GstPtr<GstMessage> message{gst_bus_pop(bus.get())}) {
            if (GST_MESSAGE_TYPE(message.get()) == GST_MESSAGE_LATENCY)
                gst_bin_recalculate_latency(GST_BIN(element.get()));
            if (GST_MESSAGE_TYPE(message.get()) == GST_MESSAGE_EOS)
                return "The capture stream ended.";
            if (GST_MESSAGE_TYPE(message.get()) == GST_MESSAGE_ERROR) {
                GError* error = nullptr;
                gst_message_parse_error(message.get(), &error, nullptr);
                std::string result = error->message;
                g_error_free(error);
                return result;
            }
        }
        return {};
    }
};

struct Device {
    unsigned index;
    std::string path;
    std::string label;
    std::string bus;
};

std::vector<Device> videoDevices()
{
    std::vector<Device> devices;
    GDir* dir = g_dir_open("/dev", 0, nullptr);
    if (!dir)
        return devices;
    while (const char* name = g_dir_read_name(dir)) {
        const std::string_view entry(name);
        if (!entry.starts_with("video"))
            continue;
        unsigned index = 0;
        const char* end = entry.data() + entry.size();
        const auto parsed = std::from_chars(entry.data() + 5, end, index);
        if (parsed.ec != std::errc{} || parsed.ptr != end)
            continue;

        std::string path = "/dev/" + std::string(entry);
        const int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        v4l2_capability capabilities{};
        const int result = ioctl(fd, VIDIOC_QUERYCAP, &capabilities);
        close(fd);
        if (result < 0)
            continue;
        const auto flags = (capabilities.capabilities & V4L2_CAP_DEVICE_CAPS)
            ? capabilities.device_caps : capabilities.capabilities;
        if (!(flags & (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_VIDEO_CAPTURE_MPLANE)))
            continue;

        const auto* card = reinterpret_cast<const char*>(capabilities.card);
        Text label(g_utf8_make_valid(card, strnlen(card, sizeof capabilities.card)), g_free);
        const auto* bus = reinterpret_cast<const char*>(capabilities.bus_info);
        devices.push_back({index, path, label.get(), std::string(bus, strnlen(bus, sizeof capabilities.bus_info))});
    }
    g_dir_close(dir);
    std::sort(devices.begin(), devices.end(),
              [](const Device& a, const Device& b) { return a.index < b.index; });
    return devices;
}

struct CairoUnref {
    void operator()(cairo_surface_t* surface) const { cairo_surface_destroy(surface); }
};
using Image = std::unique_ptr<cairo_surface_t, CairoUnref>;
using Pixbuf = std::unique_ptr<GdkPixbuf, decltype(&g_object_unref)>;

Pixbuf loadNoSignalImage(const std::string& path)
{
    int width = 0, height = 0;
    if (path.empty() || !gdk_pixbuf_get_file_info(path.c_str(), &width, &height) ||
        width <= 0 || height <= 0 || static_cast<std::int64_t>(width) * height > 32'000'000)
        return {nullptr, g_object_unref};
    return {gdk_pixbuf_new_from_file(path.c_str(), nullptr), g_object_unref};
}

Image frameImage(GstSample* sample)
{
    GstVideoInfo info{};
    if (!sample || !gst_video_info_from_caps(&info, gst_sample_get_caps(sample)))
        return {};

    auto frame = std::make_unique<GstVideoFrame>();
    if (!gst_video_frame_map(frame.get(), &info, gst_sample_get_buffer(sample), GST_MAP_READ))
        return {};

    Image image(cairo_image_surface_create_for_data(
        static_cast<unsigned char*>(GST_VIDEO_FRAME_PLANE_DATA(frame.get(), 0)),
        CAIRO_FORMAT_RGB24, GST_VIDEO_FRAME_WIDTH(frame.get()), GST_VIDEO_FRAME_HEIGHT(frame.get()),
        GST_VIDEO_FRAME_PLANE_STRIDE(frame.get(), 0)));

    // Cairo may retain the surface after the draw callback returns.
    static cairo_user_data_key_t key;
    const auto status = cairo_surface_set_user_data(image.get(), &key, frame.get(), +[](void* data) {
        auto* mapped = static_cast<GstVideoFrame*>(data);
        gst_video_frame_unmap(mapped);
        delete mapped;
    });
    if (status != CAIRO_STATUS_SUCCESS) {
        image.reset();
        gst_video_frame_unmap(frame.get());
        return {};
    }
    frame.release();
    return image;
}

bool samePicture(GstSample* a, GstSample* b)
{
    const auto first = frameImage(a);
    const auto second = frameImage(b);
    if (!first || !second)
        return false;
    const auto* firstBytes = cairo_image_surface_get_data(first.get());
    const auto* secondBytes = cairo_image_surface_get_data(second.get());
    const auto firstStride = cairo_image_surface_get_stride(first.get());
    const auto secondStride = cairo_image_surface_get_stride(second.get());
    const auto rowBytes = cairo_image_surface_get_width(first.get()) * 4;
    for (int row = 0; row < cairo_image_surface_get_height(first.get()); ++row) {
        if (std::memcmp(firstBytes + row * firstStride, secondBytes + row * secondStride, rowBytes) != 0)
            return false;
    }
    return true;
}

struct Choice {
    std::string id;
    std::string label;
};

bool likelyCaptureCard(std::string_view label)
{
    Text lower(g_ascii_strdown(label.data(), label.size()), g_free);
    const std::string_view name(lower.get());
    for (const auto marker : {"capture", "hdmi", "elgato", "cam link", "avermedia",
                              "live gamer", "magewell", "intensity", "decklink", "shadowcast"}) {
        if (name.find(marker) != std::string_view::npos)
            return true;
    }
    return false;
}

bool sameUsbDevice(std::string_view videoBus, std::string_view audioBus)
{
    if (!videoBus.starts_with("usb-"))
        return false;
    videoBus.remove_prefix(4);
    const auto separator = videoBus.find('-');
    if (separator == std::string_view::npos)
        return false;
    const auto prefix = "pci-" + std::string(videoBus.substr(0, separator)) +
        "-usb-0:" + std::string(videoBus.substr(separator + 1)) + ":";
    return audioBus.starts_with(prefix);
}

class Viewer {
public:
    explicit Viewer(GtkApplication* app);
    ~Viewer();

private:
    void refresh();
    void scheduleRefresh();
    void scheduleSave();
    void selectAudio();
    void rememberVideo(const Device& device);
    void applyCaptureSelection();
    void startVideo(bool tryHdr = true);
    std::string startHdr();
    void resizeHdr();
    void initWaylandFeatures();
    void resetWaylandFeatures();
    void updateContentHint();
    void updatePresentationHint();
    void startAudio();
    void stopVideo();
    void setVolume();
    void poll();
    bool receiveFrame();
    void frameReady();
    void queuePreviewDraw();
    void draw(GtkWidget* target, cairo_t* cr);
    void drawNoSignal(GtkWidget* target, cairo_t* cr) const;
    void chooseNoSignalImage();
    void screenshot();
    void toggleFullscreen();
    void togglePictureInPicture();
    void cycleAspect();
    void updateCursor();
    void updateSleepInhibition();
    void setLowLatency(bool enabled);
    void setHdrPreference(bool enabled);
    void toggleSettings();
    void closeSettings();
    void handleMessage(JSCValue* message);
    void updateSettings();
    void loadPreferences();
    void savePreferences() const;

    Pipeline video;
    Pipeline audio;
    GstPtr<GstElement> sink;
    GstPtr<GstElement> hdrSink;
    GstPtr<GstSample> newestFrame;
    GtkApplication* application;
    GtkWidget* window;
    GtkWidget* overlay;
    GtkWidget* canvas;
    GtkWidget* status;
    GtkWidget* settingsButton;
    GtkWidget* pipWindow = nullptr;
    GtkWidget* pipCanvas = nullptr;
    GtkNativeDialog* noSignalChooser = nullptr;
    WebKitWebView* settingsView = nullptr;
    std::vector<Device> devices;
    std::vector<Choice> videoChoices;
    std::vector<Choice> audioChoices;
    std::vector<std::string> audioBuses;
    std::string videoDevice;
    std::string preferredVideo;
    std::string preferredVideoLabel;
    std::string preferredVideoBus;
    std::string audioDevice;
    std::string audioSelection = automaticAudio;
    std::string videoStatus;
    std::string audioStatus;
    std::string resolutionFormat = "—";
    GstVideoInfo videoInfo{};
    int mode = 0;
    int frameEvent = -1;
    guint frameWatch = 0;
    guint timer = 0;
    double volume = 1.0;
    double pipOpacity = 0.9;
    int audioCaptureBuffer = 40;
    int audioPlaybackBuffer = 40;
    bool settingsReady = false;
    bool fullscreen = false;
    bool muted = false;
    bool lowLatency = true;
    bool vsync = true;
    unsigned pacing = 0;
    bool audioDrift = true;
    bool audioDiagnostics = false;
    bool hideCursor = false;
    bool preventSleep = false;
    bool panelLeft = false;
    guint sleepInhibitor = 0;
    unsigned aspect = 0;
    std::string language = "system";
    bool customNoSignal = false;
    bool dimNoSignal = true;
    unsigned noSignalFit = 0;
    std::string noSignalPath;
    Pixbuf noSignalImage{nullptr, g_object_unref};
    bool preferHdr = false;
    bool adaptiveSyncHint = true;
    bool hdrProtocol = false;
    bool gameContent = false;
    wp_content_type_v1* contentType = nullptr;
#ifdef NITLINK_WAYLAND_TEARING
    wp_tearing_control_v1* tearingControl = nullptr;
#endif
    bool hdrFrame = false;
    gint64 hdrDeadline = 0;
    std::string hdrNotice;
    int windowWidth = 1080;
    int windowHeight = 680;
    bool maximized = false;
    bool restoreFullscreen = false;
    GFileMonitor* deviceMonitor = nullptr;
    guint refreshTimer = 0;
    guint saveTimer = 0;
    unsigned audioDiscoveryRetries = 0;
};

Viewer::Viewer(GtkApplication* app) : application(app)
{
    loadPreferences();
    window = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(window), "NitLink");
    gtk_window_set_default_size(GTK_WINDOW(window), windowWidth, windowHeight);
    gtk_window_set_icon_name(GTK_WINDOW(window), appId);

    auto* header = gtk_header_bar_new();
    gtk_header_bar_set_title(GTK_HEADER_BAR(header), "NitLink");
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
    gtk_window_set_titlebar(GTK_WINDOW(window), header);
    settingsButton = gtk_button_new_from_icon_name("emblem-system-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(settingsButton, "NitLink settings (F1)");
    const auto accessible = gtk_widget_get_accessible(settingsButton);
    atk_object_set_name(accessible, "NitLink settings");
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), settingsButton);

    overlay = gtk_overlay_new();
    gtk_container_add(GTK_CONTAINER(window), overlay);
    canvas = gtk_drawing_area_new();
    gtk_widget_set_size_request(canvas, 320, 180);
    gtk_widget_set_can_focus(canvas, TRUE);
    gtk_container_add(GTK_CONTAINER(overlay), canvas);
    status = gtk_label_new("");
    gtk_label_set_line_wrap(GTK_LABEL(status), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(status), 48);
    gtk_label_set_justify(GTK_LABEL(status), GTK_JUSTIFY_CENTER);
    gtk_widget_set_halign(status, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(status, GTK_ALIGN_CENTER);
    gtk_widget_set_no_show_all(status, TRUE);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), status);
    auto* css = gtk_css_provider_new();
    gtk_widget_set_name(status, "capture-status");
    gtk_css_provider_load_from_data(css,
        "#capture-status { color:#e7edf6; background:#171d29; border:1px solid #303a4d;"
        " border-radius:8px; padding:18px 24px; }", -1, nullptr);
    gtk_style_context_add_provider(gtk_widget_get_style_context(status),
        GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);

    g_signal_connect(overlay, "get-child-position",
        G_CALLBACK(+[](GtkOverlay* container, GtkWidget* child, GdkRectangle* allocation, Viewer* self) -> gboolean {
            if (!self->settingsView || child != GTK_WIDGET(self->settingsView))
                return FALSE;
            const int width = gtk_widget_get_allocated_width(GTK_WIDGET(container));
            allocation->width = std::min(settingsWidth, width);
            allocation->height = gtk_widget_get_allocated_height(GTK_WIDGET(container));
            allocation->x = self->panelLeft ? 0 : width - allocation->width;
            allocation->y = 0;
            return TRUE;
        }), this);
    g_signal_connect(canvas, "size-allocate", G_CALLBACK(+[](GtkWidget*, GdkRectangle*, Viewer* self) {
        self->resizeHdr();
    }), this);
    g_signal_connect(canvas, "draw", G_CALLBACK(+[](GtkWidget* target, cairo_t* cr, Viewer* self) -> gboolean {
        self->draw(target, cr);
        return TRUE;
    }), this);
    g_signal_connect(settingsButton, "clicked", G_CALLBACK(+[](GtkButton*, Viewer* self) {
        self->toggleSettings();
    }), this);
    g_signal_connect_after(window, "realize", G_CALLBACK(+[](GtkWidget*, Viewer* self) {
        self->initWaylandFeatures();
    }), this);
    g_signal_connect(window, "window-state-event", G_CALLBACK(+[](GtkWidget*, GdkEventWindowState* event, Viewer* self) -> gboolean {
        self->fullscreen = (event->new_window_state & GDK_WINDOW_STATE_FULLSCREEN) != 0;
        self->maximized = (event->new_window_state & GDK_WINDOW_STATE_MAXIMIZED) != 0;
        self->updateContentHint();
        self->scheduleSave();
        return FALSE;
    }), this);
    g_signal_connect(window, "configure-event",
        G_CALLBACK(+[](GtkWidget*, GdkEventConfigure* event, Viewer* self) -> gboolean {
            if (!self->fullscreen && !self->maximized) {
                self->windowWidth = event->width;
                self->windowHeight = event->height;
                self->scheduleSave();
            }
            return FALSE;
        }), this);
    g_signal_connect(window, "key-press-event", G_CALLBACK(+[](GtkWidget*, GdkEventKey* event, Viewer* self) -> gboolean {
        if (event->keyval == GDK_KEY_F1)
            self->toggleSettings();
        else if (event->keyval == GDK_KEY_Escape && self->settingsView &&
                 gtk_widget_get_visible(GTK_WIDGET(self->settingsView)))
            self->closeSettings();
        else if (event->keyval == GDK_KEY_F11 || (event->keyval == GDK_KEY_Escape && self->fullscreen) ||
                 (event->keyval == GDK_KEY_Return && (event->state & GDK_MOD1_MASK)))
            self->toggleFullscreen();
        else if ((event->state & GDK_CONTROL_MASK) && event->keyval == GDK_KEY_s)
            self->screenshot();
        else if ((event->state & GDK_MOD1_MASK) && event->keyval == GDK_KEY_h)
            self->setHdrPreference(!self->preferHdr);
        else if ((event->state & GDK_MOD1_MASK) && event->keyval == GDK_KEY_l)
            self->setLowLatency(!self->lowLatency);
        else if ((event->state & GDK_MOD1_MASK) && event->keyval == GDK_KEY_a)
            self->cycleAspect();
        else if ((event->state & GDK_MOD1_MASK) && event->keyval == GDK_KEY_o)
            self->togglePictureInPicture();
        else
            return FALSE;
        return TRUE;
    }), this);
    g_signal_connect(window, "unrealize", G_CALLBACK(+[](GtkWidget*, Viewer* self) {
        if (self->hdrSink)
            self->video.stop();
        self->resetWaylandFeatures();
    }), this);
    g_signal_connect(window, "destroy", G_CALLBACK(+[](GtkWidget*, Viewer* self) { delete self; }), this);

    frameEvent = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (frameEvent >= 0) {
        frameWatch = g_unix_fd_add(frameEvent, G_IO_IN, +[](gint fd, GIOCondition, gpointer data) -> gboolean {
            std::uint64_t arrivals;
            if (read(fd, &arrivals, sizeof arrivals) == sizeof arrivals)
                static_cast<Viewer*>(data)->frameReady();
            return G_SOURCE_CONTINUE;
        }, this);
    }
    timer = g_timeout_add(frameWatch ? 100 : 8, +[](gpointer data) -> gboolean {
        auto* self = static_cast<Viewer*>(data);
        self->poll();
        if (!self->frameWatch && self->receiveFrame())
            self->queuePreviewDraw();
        return G_SOURCE_CONTINUE;
    }, this);

    GFile* dev = g_file_new_for_path("/dev");
    deviceMonitor = g_file_monitor_directory(dev, G_FILE_MONITOR_NONE, nullptr, nullptr);
    g_object_unref(dev);
    if (deviceMonitor) {
        g_signal_connect(deviceMonitor, "changed", G_CALLBACK(+[](GFileMonitor*, GFile* file,
            GFile*, GFileMonitorEvent, Viewer* self) {
            Text name(g_file_get_basename(file), g_free);
            if (g_str_has_prefix(name.get(), "video") || g_strcmp0(name.get(), "snd") == 0) {
                self->audioDiscoveryRetries = 0;
                self->scheduleRefresh();
            }
        }), this);
    }
    if (maximized)
        gtk_window_maximize(GTK_WINDOW(window));
    if (restoreFullscreen)
        gtk_window_fullscreen(GTK_WINDOW(window));
    gtk_widget_show_all(window);
    updateSleepInhibition();
    refresh();
    gtk_window_present(GTK_WINDOW(window));
}

Viewer::~Viewer()
{
    if (noSignalChooser) {
        gtk_native_dialog_destroy(noSignalChooser);
        g_object_unref(noSignalChooser);
    }
    if (pipWindow) {
        g_signal_handlers_disconnect_by_data(pipWindow, this);
        gtk_widget_destroy(pipWindow);
    }
    if (sleepInhibitor)
        gtk_application_uninhibit(application, sleepInhibitor);
    g_signal_handlers_disconnect_by_data(window, this);
    resetWaylandFeatures();
    if (deviceMonitor) {
        g_file_monitor_cancel(deviceMonitor);
        g_object_unref(deviceMonitor);
    }
    if (refreshTimer)
        g_source_remove(refreshTimer);
    if (saveTimer)
        g_source_remove(saveTimer);
    savePreferences();
    g_source_remove(timer);
    if (frameWatch)
        g_source_remove(frameWatch);
    video.stop();
    if (frameEvent >= 0)
        close(frameEvent);
}

void Viewer::scheduleRefresh()
{
    if (refreshTimer)
        g_source_remove(refreshTimer);
    refreshTimer = g_timeout_add(750, +[](gpointer data) -> gboolean {
        auto* self = static_cast<Viewer*>(data);
        self->refreshTimer = 0;
        self->refresh();
        return G_SOURCE_REMOVE;
    }, this);
}

void Viewer::rememberVideo(const Device& device)
{
    preferredVideo = device.path;
    preferredVideoLabel = device.label;
    preferredVideoBus = device.bus;
}

void Viewer::refresh()
{
    devices = videoDevices();
    videoChoices = {{"", "Select a capture device"}};
    for (const auto& device : devices)
        videoChoices.push_back({device.path, device.label + " (" + device.path + ")"});

    audioChoices = {{automaticAudio, "Automatic (capture card)"}, {"", "Off"}};
    audioBuses = {"", ""};
    GstDeviceProvider* provider = gst_device_provider_factory_get_by_name("pulsedeviceprovider");
    if (provider) {
        GList* sources = gst_device_provider_get_devices(provider);
        for (GList* entry = sources; entry; entry = entry->next) {
            auto* device = GST_DEVICE(entry->data);
            if (!gst_device_has_classes(device, "Audio/Source"))
                continue;
            GstPtr<GstElement> source(gst_device_create_element(device, nullptr));
            if (!source)
                continue;
            char* rawId = nullptr;
            g_object_get(source.get(), "device", &rawId, nullptr);
            Text id(rawId, g_free);
            if (!id || !*id || g_str_has_suffix(id.get(), ".monitor"))
                continue;
            Text name(gst_device_get_display_name(device), g_free);
            GstStructure* properties = gst_device_get_properties(device);
            const char* bus = properties ? gst_structure_get_string(properties, "device.bus_path") : nullptr;
            audioChoices.push_back({id.get(), name.get()});
            audioBuses.emplace_back(bus ? bus : "");
            if (properties)
                gst_structure_free(properties);
        }
        for (GList* entry = sources; entry; entry = entry->next)
            gst_object_unref(entry->data);
        g_list_free(sources);
        gst_object_unref(provider);
    }
    if (!audioSelection.empty() && audioSelection != automaticAudio &&
        std::none_of(audioChoices.begin(), audioChoices.end(),
                     [&](const Choice& choice) { return choice.id == audioSelection; }))
        audioChoices.push_back({audioSelection, "Saved input (disconnected)"});
    applyCaptureSelection();
}

void Viewer::applyCaptureSelection()
{
    auto selected = devices.end();
    if (!preferredVideo.empty()) {
        selected = std::find_if(devices.begin(), devices.end(), [&](const Device& device) {
            return device.path == preferredVideo && device.label == preferredVideoLabel &&
                (preferredVideoBus.empty() || device.bus == preferredVideoBus);
        });
        if (selected == devices.end() && !preferredVideoBus.empty()) {
            selected = std::find_if(devices.begin(), devices.end(), [&](const Device& device) {
                return device.label == preferredVideoLabel && device.bus == preferredVideoBus;
            });
        }
    } else {
        selected = std::find_if(devices.begin(), devices.end(), [](const Device& device) {
            return likelyCaptureCard(device.label);
        });
    }

    const std::string next = selected == devices.end() ? "" : selected->path;
    if (selected != devices.end() &&
        (preferredVideo != selected->path || preferredVideoBus != selected->bus)) {
        rememberVideo(*selected);
        scheduleSave();
    }
    if (next != videoDevice || (!next.empty() && !video.element) || videoStatus.empty()) {
        videoDevice = next;
        startVideo();
    }
    selectAudio();
    updateSettings();
}

void Viewer::selectAudio()
{
    std::string next;
    if (audioSelection == automaticAudio) {
        const auto selected = std::find_if(devices.begin(), devices.end(),
            [&](const Device& device) { return device.path == videoDevice; });
        if (selected != devices.end()) {
            for (std::size_t i = 2; i < audioBuses.size(); ++i) {
                if (sameUsbDevice(selected->bus, audioBuses[i])) {
                    next = audioChoices[i].id;
                    break;
                }
            }
            if (next.empty()) {
                // Use the label only if it identifies exactly one capture-card input.
                for (std::size_t i = 2; i < audioBuses.size(); ++i) {
                    if (g_ascii_strcasecmp(selected->label.c_str(), audioChoices[i].label.c_str()) != 0)
                        continue;
                    if (!next.empty()) {
                        next.clear();
                        break;
                    }
                    next = audioChoices[i].id;
                }
            }
        }
    } else {
        for (std::size_t i = 2; i < audioBuses.size(); ++i) {
            if (audioChoices[i].id == audioSelection) {
                next = audioSelection;
                break;
            }
        }
    }
    if (next != audioDevice || (!next.empty() && !audio.element) || audioStatus.empty()) {
        audioDevice = std::move(next);
        startAudio();
    } else if (audioDevice.empty()) {
        startAudio();
    }
    // PipeWire may publish the matching audio node after the V4L2 hotplug event.
    if (!videoDevice.empty() && audioSelection == automaticAudio && audioDevice.empty() &&
        audioDiscoveryRetries < 4) {
        ++audioDiscoveryRetries;
        scheduleRefresh();
    }
}

std::string preferencesPath()
{
    return std::string(g_get_user_config_dir()) + "/nitlink/viewer.ini";
}

void Viewer::loadPreferences()
{
    GKeyFile* config = g_key_file_new();
    if (g_key_file_load_from_file(config, preferencesPath().c_str(), G_KEY_FILE_NONE, nullptr)) {
        const auto string = [config](const char* key) {
            Text value(g_key_file_get_string(config, "Viewer", key, nullptr), g_free);
            return value ? std::string(value.get()) : std::string();
        };
        mode = std::clamp(g_key_file_get_integer(config, "Viewer", "mode", nullptr),
            0, static_cast<int>(std::size(modes)) - 1);
        if (g_key_file_has_key(config, "Viewer", "low-latency", nullptr))
            lowLatency = g_key_file_get_boolean(config, "Viewer", "low-latency", nullptr);
        if (g_key_file_has_key(config, "Viewer", "vsync", nullptr))
            vsync = g_key_file_get_boolean(config, "Viewer", "vsync", nullptr);
        if (g_key_file_has_key(config, "Viewer", "audio-drift", nullptr))
            audioDrift = g_key_file_get_boolean(config, "Viewer", "audio-drift", nullptr);
        if (const auto saved = string("pacing"); !saved.empty()) {
            const auto position = std::find(std::begin(pacingModes), std::end(pacingModes), saved);
            if (position != std::end(pacingModes))
                pacing = position - std::begin(pacingModes);
        }
        hideCursor = g_key_file_get_boolean(config, "Viewer", "hide-cursor", nullptr);
        preventSleep = g_key_file_get_boolean(config, "Viewer", "prevent-sleep", nullptr);
        panelLeft = g_key_file_get_boolean(config, "Viewer", "panel-left", nullptr);
        aspect = std::clamp(g_key_file_get_integer(config, "Viewer", "aspect", nullptr),
            0, static_cast<int>(std::size(aspectPresets) - 1));
        if (const auto saved = string("language");
            std::find(std::begin(languages), std::end(languages), saved) != std::end(languages))
            language = saved;
        customNoSignal = g_key_file_get_boolean(config, "Viewer", "custom-no-signal", nullptr);
        if (g_key_file_has_key(config, "Viewer", "dim-no-signal", nullptr))
            dimNoSignal = g_key_file_get_boolean(config, "Viewer", "dim-no-signal", nullptr);
        noSignalFit = std::clamp(g_key_file_get_integer(config, "Viewer", "no-signal-fit", nullptr),
            0, static_cast<int>(std::size(noSignalFits) - 1));
        noSignalPath = string("no-signal-image");
        if (customNoSignal)
            noSignalImage = loadNoSignalImage(noSignalPath);
        muted = g_key_file_get_boolean(config, "Viewer", "muted", nullptr);
        preferHdr = g_key_file_get_boolean(config, "Viewer", "prefer-hdr10", nullptr);
        if (g_key_file_has_key(config, "Viewer", "adaptive-sync-hint", nullptr))
            adaptiveSyncHint = g_key_file_get_boolean(config, "Viewer", "adaptive-sync-hint", nullptr);
        const double gain = g_key_file_get_double(config, "Viewer", "volume", nullptr);
        if (g_key_file_has_key(config, "Viewer", "volume", nullptr) && gain >= 0.0 && gain <= 1.0)
            volume = gain;
        const double opacity = g_key_file_get_double(config, "Viewer", "pip-opacity", nullptr);
        if (opacity >= 0.1 && opacity <= 1.0)
            pipOpacity = opacity;
        for (const auto& [key, target] : {
                 std::pair{"audio-capture-buffer-ms", &audioCaptureBuffer},
                 std::pair{"audio-playback-buffer-ms", &audioPlaybackBuffer}}) {
            const int ms = g_key_file_get_integer(config, "Viewer", key, nullptr);
            if (ms >= 20 && ms <= 100)
                *target = ms;
        }
        preferredVideo = string("video-device");
        preferredVideoLabel = string("video-label");
        if (const auto suffix = preferredVideoLabel.rfind(" (/dev/video"); suffix != std::string::npos)
            preferredVideoLabel.erase(suffix);
        preferredVideoBus = string("video-bus");
        if (g_key_file_has_key(config, "Viewer", "audio-selection", nullptr))
            audioSelection = string("audio-selection");
        else if (const auto previous = string("audio-device"); !previous.empty())
            audioSelection = previous;
        const int width = g_key_file_get_integer(config, "Window", "width", nullptr);
        const int height = g_key_file_get_integer(config, "Window", "height", nullptr);
        if (width >= 320 && width <= 7680 && height >= 180 && height <= 4320) {
            windowWidth = width;
            windowHeight = height;
        }
        maximized = g_key_file_get_boolean(config, "Window", "maximized", nullptr);
        restoreFullscreen = g_key_file_get_boolean(config, "Window", "fullscreen", nullptr);
    }
    g_key_file_unref(config);
}

void Viewer::savePreferences() const
{
    const auto path = preferencesPath();
    Text directory(g_path_get_dirname(path.c_str()), g_free);
    if (g_mkdir_with_parents(directory.get(), 0700) != 0)
        return;
    GKeyFile* config = g_key_file_new();
    g_key_file_set_integer(config, "Viewer", "mode", mode);
    g_key_file_set_boolean(config, "Viewer", "low-latency", lowLatency);
    g_key_file_set_boolean(config, "Viewer", "vsync", vsync);
    g_key_file_set_boolean(config, "Viewer", "audio-drift", audioDrift);
    g_key_file_set_string(config, "Viewer", "pacing", pacingModes[pacing].data());
    g_key_file_set_boolean(config, "Viewer", "hide-cursor", hideCursor);
    g_key_file_set_boolean(config, "Viewer", "prevent-sleep", preventSleep);
    g_key_file_set_boolean(config, "Viewer", "panel-left", panelLeft);
    g_key_file_set_integer(config, "Viewer", "aspect", aspect);
    g_key_file_set_string(config, "Viewer", "language", language.c_str());
    g_key_file_set_boolean(config, "Viewer", "custom-no-signal", customNoSignal);
    g_key_file_set_boolean(config, "Viewer", "dim-no-signal", dimNoSignal);
    g_key_file_set_integer(config, "Viewer", "no-signal-fit", noSignalFit);
    g_key_file_set_string(config, "Viewer", "no-signal-image", noSignalPath.c_str());
    g_key_file_set_boolean(config, "Viewer", "muted", muted);
    g_key_file_set_boolean(config, "Viewer", "prefer-hdr10", preferHdr);
    g_key_file_set_boolean(config, "Viewer", "adaptive-sync-hint", adaptiveSyncHint);
    g_key_file_set_double(config, "Viewer", "volume", volume);
    g_key_file_set_double(config, "Viewer", "pip-opacity", pipOpacity);
    g_key_file_set_integer(config, "Viewer", "audio-capture-buffer-ms", audioCaptureBuffer);
    g_key_file_set_integer(config, "Viewer", "audio-playback-buffer-ms", audioPlaybackBuffer);
    g_key_file_set_string(config, "Viewer", "video-device", preferredVideo.c_str());
    g_key_file_set_string(config, "Viewer", "video-label", preferredVideoLabel.c_str());
    g_key_file_set_string(config, "Viewer", "video-bus", preferredVideoBus.c_str());
    g_key_file_set_string(config, "Viewer", "audio-selection", audioSelection.c_str());
    g_key_file_set_integer(config, "Window", "width", windowWidth);
    g_key_file_set_integer(config, "Window", "height", windowHeight);
    g_key_file_set_boolean(config, "Window", "maximized", maximized);
    g_key_file_set_boolean(config, "Window", "fullscreen", fullscreen);
    GError* error = nullptr;
    if (!g_key_file_save_to_file(config, path.c_str(), &error)) {
        g_warning("Could not save NitLink preferences: %s", error->message);
        g_error_free(error);
    }
    g_key_file_unref(config);
}

void Viewer::scheduleSave()
{
    if (saveTimer)
        g_source_remove(saveTimer);
    saveTimer = g_timeout_add(350, +[](gpointer data) -> gboolean {
        auto* self = static_cast<Viewer*>(data);
        self->saveTimer = 0;
        self->savePreferences();
        return G_SOURCE_REMOVE;
    }, this);
}

std::string videoPipeline(const char* modeCaps)
{
    std::string caps = "video/x-raw;image/jpeg";
    if (*modeCaps)
        caps = std::string("video/x-raw,") + modeCaps + ";image/jpeg," + modeCaps;
    return "v4l2src name=capture ! capsfilter caps=\"" + caps + "\"" +
        latestCaptureFrame + " ! decodebin" + videoOutput;
}

void Viewer::initWaylandFeatures()
{
    auto* gdkDisplay = gtk_widget_get_display(window);
    if (!GDK_IS_WAYLAND_DISPLAY(gdkDisplay))
        return;
    auto* display = gdk_wayland_display_get_wl_display(gdkDisplay);
    auto* surface = gdk_wayland_window_get_wl_surface(gtk_widget_get_window(window));
    if (!surface)
        return;

    auto* queue = wl_display_create_queue(display);
    if (!queue)
        return;
    auto* registry = wl_display_get_registry(display);
    if (!registry) {
        wl_event_queue_destroy(queue);
        return;
    }
    wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(registry), queue);
    struct Features {
        bool color = false;
        wp_content_type_manager_v1* content = nullptr;
#ifdef NITLINK_WAYLAND_TEARING
        wp_tearing_control_manager_v1* tearing = nullptr;
#endif
    } features;
    const wl_registry_listener listener = {
        +[](void* data, wl_registry* registry, std::uint32_t name, const char* interface, std::uint32_t) {
            auto& features = *static_cast<Features*>(data);
            if (g_strcmp0(interface, "wp_color_manager_v1") == 0) {
                features.color = true;
            } else if (g_strcmp0(interface, wp_content_type_manager_v1_interface.name) == 0) {
                features.content = static_cast<wp_content_type_manager_v1*>(
                    wl_registry_bind(registry, name, &wp_content_type_manager_v1_interface, 1));
#ifdef NITLINK_WAYLAND_TEARING
            } else if (g_strcmp0(interface, wp_tearing_control_manager_v1_interface.name) == 0) {
                features.tearing = static_cast<wp_tearing_control_manager_v1*>(
                    wl_registry_bind(registry, name, &wp_tearing_control_manager_v1_interface, 1));
#endif
            }
        },
        +[](void*, wl_registry*, std::uint32_t) {}
    };
    wl_registry_add_listener(registry, &listener, &features);
    if (wl_display_roundtrip_queue(display, queue) >= 0) {
        hdrProtocol = features.color;
        if (features.content) {
            wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(features.content), nullptr);
            contentType = wp_content_type_manager_v1_get_surface_content_type(features.content, surface);
        }
#ifdef NITLINK_WAYLAND_TEARING
        if (features.tearing) {
            wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(features.tearing), nullptr);
            tearingControl = wp_tearing_control_manager_v1_get_tearing_control(features.tearing, surface);
            updatePresentationHint();
        }
#endif
    }
    if (features.content)
        wp_content_type_manager_v1_destroy(features.content);
#ifdef NITLINK_WAYLAND_TEARING
    if (features.tearing)
        wp_tearing_control_manager_v1_destroy(features.tearing);
#endif
    wl_registry_destroy(registry);
    wl_event_queue_destroy(queue);
}

void Viewer::resetWaylandFeatures()
{
#ifdef NITLINK_WAYLAND_TEARING
    if (tearingControl)
        wp_tearing_control_v1_destroy(tearingControl);
    tearingControl = nullptr;
#endif
    if (contentType)
        wp_content_type_v1_destroy(contentType);
    contentType = nullptr;
    hdrProtocol = false;
    gameContent = false;
}

void Viewer::updatePresentationHint()
{
#ifdef NITLINK_WAYLAND_TEARING
    if (!tearingControl)
        return;
    wp_tearing_control_v1_set_presentation_hint(tearingControl, vsync
        ? WP_TEARING_CONTROL_V1_PRESENTATION_HINT_VSYNC
        : WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC);
#endif
}

void Viewer::updateContentHint()
{
    const bool game = adaptiveSyncHint && fullscreen && (newestFrame || hdrFrame);
    if (contentType && game != gameContent) {
        wp_content_type_v1_set_content_type(contentType,
            game ? WP_CONTENT_TYPE_V1_TYPE_GAME : WP_CONTENT_TYPE_V1_TYPE_NONE);
        gameContent = game;
    }
}

std::string Viewer::startHdr()
{
    auto* display = gtk_widget_get_display(window);
    if (!GDK_IS_WAYLAND_DISPLAY(display))
        return "HDR10 requires a native Wayland session.";
    auto* wayland = gdk_wayland_display_get_wl_display(display);
    if (!hdrProtocol)
        return "This Wayland compositor does not expose color management.";
    auto* surface = gdk_wayland_window_get_wl_surface(gtk_widget_get_window(window));
    if (!surface)
        return "The Wayland preview surface is unavailable.";

    guint major = 0, minor = 0, micro = 0, nano = 0;
    gst_version(&major, &minor, &micro, &nano);
    if (major == 1 && minor < 28)
        return "HDR10 requires GStreamer 1.28 or later.";

    std::string caps = "video/x-raw,format=P010_10LE,colorimetry=bt2100-pq";
    if (*modes[mode].caps)
        caps += "," + std::string(modes[mode].caps);
    // Compositors can reject planar P010 in shared memory while accepting
    // 10-bit RGB. Preserve PQ and BT.2020 when converting the pixel layout.
    const GstVideoColorimetry rgbPq = {
        GST_VIDEO_COLOR_RANGE_0_255, GST_VIDEO_COLOR_MATRIX_RGB,
        GST_VIDEO_TRANSFER_SMPTE2084, GST_VIDEO_COLOR_PRIMARIES_BT2020
    };
    Text rgbColor(gst_video_colorimetry_to_string(&rgbPq), g_free);
    const std::string outputCaps = "video/x-raw,format=P010_10LE,colorimetry=bt2100-pq;"
        "video/x-raw,format=(string){BGR10A2_LE,RGB10A2_LE,BGR10x2_LE,RGB10x2_LE},colorimetry=" +
        std::string(rgbColor.get());
    auto error = video.build("v4l2src name=capture ! capsfilter caps=\"" + caps +
        "\"" + latestCaptureFrame + " ! videoconvert ! capsfilter caps=\"" + outputCaps +
        "\" ! waylandsink name=hdr force-aspect-ratio=true");
    if (!error.empty())
        return error;
    auto source = video.child("capture");
    g_object_set(source.get(), "device", videoDevice.c_str(), nullptr);
    hdrSink = video.child("hdr");
    configureVideoTiming(hdrSink.get(), lowLatency, 15 * GST_MSECOND);
    auto* context = gst_wl_display_handle_context_new(wayland);
    gst_element_set_context(hdrSink.get(), context);
    gst_context_unref(context);
    gst_video_overlay_set_window_handle(GST_VIDEO_OVERLAY(hdrSink.get()),
        reinterpret_cast<guintptr>(surface));
    resizeHdr();
    if (video.play())
        return {};
    error = video.failure();
    return error.empty() ? "Could not start the Wayland HDR sink." : error;
}

void Viewer::resizeHdr()
{
    if (!hdrSink)
        return;
    int x = 0, y = 0;
    if (!gtk_widget_translate_coordinates(canvas, window, 0, 0, &x, &y))
        return;
    int width = gtk_widget_get_allocated_width(canvas);
    if (settingsView && gtk_widget_get_visible(GTK_WIDGET(settingsView))) {
        const int sidebarWidth = std::min(settingsWidth, width);
        width -= sidebarWidth;
        if (panelLeft)
            x += sidebarWidth;
    }
    const int height = gtk_widget_get_allocated_height(canvas);
    gst_video_overlay_set_render_rectangle(GST_VIDEO_OVERLAY(hdrSink.get()), x, y,
        std::max(1, width), std::max(1, height));
}

void Viewer::startVideo(bool tryHdr)
{
    stopVideo();
    if (tryHdr)
        hdrNotice.clear();
    if (tryHdr && preferHdr && !videoDevice.empty()) {
        auto error = startHdr();
        if (error.empty()) {
            if (pipWindow)
                gtk_widget_destroy(pipWindow);
            hdrDeadline = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
            videoStatus = "Waiting for a P010 HDR10 signal…";
            updateSettings();
            return;
        }
        hdrNotice = "HDR10 unavailable. Using SDR. " + error;
        stopVideo();
    }
    if (videoDevice.empty()) {
        videoStatus = videoChoices.size() == 1
            ? "Connect your capture card to start the preview."
            : "Choose your capture device in Settings (F1).";
        if (!preferredVideoLabel.empty())
            videoStatus = "Waiting for " + preferredVideoLabel + " to reconnect.";
    } else {
        auto error = video.build(videoPipeline(modes[mode].caps));
        if (error.empty()) {
            auto source = video.child("capture");
            g_object_set(source.get(), "device", videoDevice.c_str(), nullptr);
            sink = video.child("preview");
            configureVideoTiming(sink.get(), lowLatency, 20 * GST_MSECOND);
            if (frameWatch) {
                GstAppSinkCallbacks callbacks{};
                callbacks.new_sample = +[](GstAppSink*, gpointer data) {
                    const int fd = GPOINTER_TO_INT(data);
                    const std::uint64_t arrival = 1;
                    const auto written = write(fd, &arrival, sizeof arrival);
                    (void)written;
                    return GST_FLOW_OK;
                };
                gst_app_sink_set_callbacks(GST_APP_SINK(sink.get()), &callbacks, GINT_TO_POINTER(frameEvent), nullptr);
            }
            if (video.play()) {
                videoStatus = "Waiting for video…";
            } else {
                error = video.failure();
                if (error.empty())
                    error = "Could not start video capture.";
                stopVideo();
            }
        }
        if (!error.empty())
            videoStatus = std::move(error);
    }
    updateSettings();
}

void Viewer::stopVideo()
{
    video.stop();
    sink.reset();
    hdrSink.reset();
    hdrFrame = false;
    hdrDeadline = 0;
    newestFrame.reset();
    videoInfo = {};
    resolutionFormat = "—";
    queuePreviewDraw();
}

void Viewer::startAudio()
{
    audio.stop();
    if (audioDevice.empty()) {
        auto* factory = gst_element_factory_find("pulsesrc");
        if (!factory)
            audioStatus = "Audio unavailable. Install the GStreamer PulseAudio plugin.";
        else if (audioSelection.empty())
            audioStatus = "Audio off";
        else if (audioSelection == automaticAudio)
            audioStatus = "Waiting for a matching capture-card audio input";
        else
            audioStatus = "Waiting for the saved audio input to reconnect";
        if (factory)
            gst_object_unref(factory);
    } else {
        auto error = audio.build(std::string("pulsesrc name=input slave-method=") + (audioDrift ? "skew" : "none") +
            " buffer-time=" + std::to_string(audioCaptureBuffer * 1000) +
            " latency-time=10000 ! audioconvert ! audioresample ! volume name=gain ! pulsesink buffer-time=" +
            std::to_string(audioPlaybackBuffer * 1000) + " latency-time=10000 slave-method=" +
            (audioDrift ? "skew" : "none"));
        if (error.empty()) {
            auto source = audio.child("input");
            g_object_set(source.get(), "device", audioDevice.c_str(), nullptr);
            setVolume();
            if (audio.play()) {
                audioStatus = "Capture audio enabled";
            } else {
                error = audio.failure();
                if (error.empty())
                    error = "Could not start audio capture.";
            }
        }
        if (!error.empty()) {
            audio.stop();
            audioStatus = std::move(error);
        }
    }
    updateSettings();
}

void Viewer::setVolume()
{
    if (audio.element) {
        auto gain = audio.child("gain");
        g_object_set(gain.get(), "volume", volume, "mute", muted, nullptr);
    }
}

void Viewer::setLowLatency(bool enabled)
{
    if (lowLatency == enabled)
        return;
    lowLatency = enabled;
    scheduleSave();
    if (sink)
        configureVideoTiming(sink.get(), lowLatency, 20 * GST_MSECOND);
    if (hdrSink)
        configureVideoTiming(hdrSink.get(), lowLatency, 15 * GST_MSECOND);
    updateSettings();
}

void Viewer::setHdrPreference(bool enabled)
{
    preferHdr = enabled;
    scheduleSave();
    startVideo();
}

void Viewer::poll()
{
    bool changed = false;
    if (auto error = video.failure(); !error.empty()) {
        if (hdrSink) {
            hdrNotice = "HDR10 unavailable. Using SDR. " + error;
            startVideo(false);
        } else {
            stopVideo();
            videoStatus = std::move(error);
        }
        changed = true;
    }
    if (hdrSink && !hdrFrame) {
        GstSample* rawSample = nullptr;
        g_object_get(hdrSink.get(), "last-sample", &rawSample, nullptr);
        GstPtr<GstSample> sample(rawSample);
        if (sample && gst_video_info_from_caps(&videoInfo, gst_sample_get_caps(sample.get()))) {
            hdrFrame = true;
            resolutionFormat = "P010 · BT.2020 / PQ";
            videoStatus = "P010 HDR10 signal received";
            changed = true;
        } else if (g_get_monotonic_time() >= hdrDeadline) {
            hdrNotice = "HDR10 unavailable. Using SDR. No P010 HDR10 frame arrived.";
            startVideo(false);
            changed = true;
        }
    }
    if (auto error = audio.failure(); !error.empty()) {
        audio.stop();
        audioStatus = std::move(error);
        changed = true;
    }
    if (changed)
        updateSettings();
}

bool Viewer::receiveFrame()
{
    if (!sink)
        return false;
    GstPtr<GstSample> sample(gst_app_sink_try_pull_sample(GST_APP_SINK(sink.get()), 0));
    if (!sample)
        return false;
    const bool formatChanged = !newestFrame ||
        !gst_caps_is_equal(gst_sample_get_caps(sample.get()), gst_sample_get_caps(newestFrame.get()));
    if (pacing == 2 && !formatChanged && samePicture(sample.get(), newestFrame.get())) {
        newestFrame = std::move(sample);
        return false;
    }
    newestFrame = std::move(sample);
    if (formatChanged) {
        gst_video_info_from_caps(&videoInfo, gst_sample_get_caps(newestFrame.get()));
        auto source = video.child("capture");
        {
            GstPtr<GstObject> pad(GST_OBJECT(gst_element_get_static_pad(source.get(), "src")));
            GstCaps* caps = gst_pad_get_current_caps(GST_PAD(pad.get()));
            if (caps) {
                const GstStructure* spec = gst_caps_get_structure(caps, 0);
                const char* format = gst_structure_get_string(spec, "format");
                resolutionFormat = format ? format : gst_structure_get_name(spec);
                gst_caps_unref(caps);
            }
        }
        videoStatus = "Video preview active";
        updateSettings();
    }
    return true;
}

void Viewer::frameReady()
{
    if (pacing == 0 || receiveFrame())
        queuePreviewDraw();
}

void Viewer::queuePreviewDraw()
{
    gtk_widget_queue_draw(canvas);
    if (pipCanvas)
        gtk_widget_queue_draw(pipCanvas);
}

void Viewer::draw(GtkWidget* target, cairo_t* cr)
{
    // GTK can coalesce frame notifications while waiting to repaint.
    if (pacing == 0)
        receiveFrame();
    Image frame = frameImage(newestFrame.get());
    if (!frame) {
        drawNoSignal(target, cr);
        return;
    }

    const int frameWidth = cairo_image_surface_get_width(frame.get());
    const int frameHeight = cairo_image_surface_get_height(frame.get());
    const double width = gtk_widget_get_allocated_width(target);
    const double height = gtk_widget_get_allocated_height(target);
    const double preset = aspectPresets[aspect].ratio;
    const double ratio = preset > 0 ? preset :
        static_cast<double>(frameWidth) * std::max(1, videoInfo.par_n) /
        (frameHeight * std::max(1, videoInfo.par_d));
    const double pictureWidth = preset < 0 ? width : std::min(width, height * ratio);
    const double pictureHeight = preset < 0 ? height : std::min(height, width / ratio);
    if (pictureWidth < width || pictureHeight < height) {
        cairo_set_source_rgb(cr, 0.025, 0.025, 0.025);
        cairo_paint(cr);
    }
    cairo_translate(cr, (width - pictureWidth) / 2, (height - pictureHeight) / 2);
    cairo_scale(cr, pictureWidth / frameWidth, pictureHeight / frameHeight);
    cairo_set_source_surface(cr, frame.get(), 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
    cairo_rectangle(cr, 0, 0, frameWidth, frameHeight);
    cairo_fill(cr);
}

void Viewer::drawNoSignal(GtkWidget* target, cairo_t* cr) const
{
    cairo_set_source_rgb(cr, 0.025, 0.025, 0.025);
    cairo_paint(cr);
    if (!customNoSignal || !noSignalImage || hdrFrame)
        return;
    const double width = gtk_widget_get_allocated_width(target);
    const double height = gtk_widget_get_allocated_height(target);
    const double imageWidth = gdk_pixbuf_get_width(noSignalImage.get());
    const double imageHeight = gdk_pixbuf_get_height(noSignalImage.get());
    double scaleX = width / imageWidth;
    double scaleY = height / imageHeight;
    if (noSignalFit != 2)
        scaleX = scaleY = noSignalFit == 0 ? std::min(scaleX, scaleY) : std::max(scaleX, scaleY);
    cairo_translate(cr, (width - imageWidth * scaleX) / 2, (height - imageHeight * scaleY) / 2);
    cairo_scale(cr, scaleX, scaleY);
    gdk_cairo_set_source_pixbuf(cr, noSignalImage.get(), 0, 0);
    cairo_paint_with_alpha(cr, dimNoSignal ? 0.45 : 1.0);
}

void Viewer::chooseNoSignalImage()
{
    if (noSignalChooser)
        return;
    auto* dialog = gtk_file_chooser_native_new("Choose a no-signal image", GTK_WINDOW(window),
        GTK_FILE_CHOOSER_ACTION_OPEN, "_Open", "_Cancel");
    noSignalChooser = GTK_NATIVE_DIALOG(dialog);
    gtk_native_dialog_set_modal(noSignalChooser, TRUE);
    auto* filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "Images");
    gtk_file_filter_add_pixbuf_formats(filter);
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dialog), filter);
    g_signal_connect(dialog, "response", G_CALLBACK(+[](GtkNativeDialog* chooser, int response, Viewer* self) {
        self->noSignalChooser = nullptr;
        if (response == GTK_RESPONSE_ACCEPT) {
            Text path(gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(chooser)), g_free);
            if (path && g_utf8_validate(path.get(), -1, nullptr)) {
                auto image = loadNoSignalImage(path.get());
                if (image) {
                    self->noSignalPath = path.get();
                    self->noSignalImage = std::move(image);
                    self->scheduleSave();
                    self->queuePreviewDraw();
                    self->updateSettings();
                    g_object_unref(chooser);
                    return;
                }
            }
            auto* error = gtk_message_dialog_new(GTK_WINDOW(self->window),
                static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
                GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "Choose a readable image up to 32 megapixels.");
            g_signal_connect_swapped(error, "response", G_CALLBACK(gtk_widget_destroy), error);
            gtk_widget_show(error);
        }
        g_object_unref(chooser);
    }), this);
    gtk_native_dialog_show(noSignalChooser);
}

void saveImage(cairo_surface_t* image, GFile* file, GError** error)
{
    GByteArray* png = g_byte_array_new();
    const auto status = cairo_surface_write_to_png_stream(image,
        +[](void* target, const unsigned char* data, unsigned int length) {
            g_byte_array_append(static_cast<GByteArray*>(target), data, length);
            return CAIRO_STATUS_SUCCESS;
        }, png);
    if (status == CAIRO_STATUS_SUCCESS) {
        g_file_replace_contents(file, reinterpret_cast<const char*>(png->data), png->len,
            nullptr, FALSE, G_FILE_CREATE_NONE, nullptr, nullptr, error);
    } else {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, cairo_status_to_string(status));
    }
    g_byte_array_unref(png);
}

void Viewer::screenshot()
{
    Image frame = frameImage(newestFrame.get());
    if (!frame)
        return;

    auto* dialog = gtk_file_chooser_native_new(
        "Save screenshot", GTK_WINDOW(window), GTK_FILE_CHOOSER_ACTION_SAVE, "Save", "Cancel");
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dialog), "NitLink.png");
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dialog), TRUE);
    // Retain the selected frame while the chooser is open and playback continues.
    g_object_set_data_full(G_OBJECT(dialog), "screenshot", frame.release(), +[](gpointer data) {
        cairo_surface_destroy(static_cast<cairo_surface_t*>(data));
    });
    g_signal_connect(dialog, "response", G_CALLBACK(+[](GtkNativeDialog* chooser, int response, gpointer) {
        if (response == GTK_RESPONSE_ACCEPT) {
            GFile* file = gtk_file_chooser_get_file(GTK_FILE_CHOOSER(chooser));
            auto* image = static_cast<cairo_surface_t*>(g_object_get_data(G_OBJECT(chooser), "screenshot"));
            GError* error = nullptr;
            if (file)
                saveImage(image, file, &error);
            if (error) {
                auto* alert = gtk_message_dialog_new(gtk_native_dialog_get_transient_for(chooser),
                    static_cast<GtkDialogFlags>(GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT),
                    GTK_MESSAGE_ERROR,
                    GTK_BUTTONS_CLOSE, "%s", error->message);
                g_signal_connect_swapped(alert, "response", G_CALLBACK(gtk_widget_destroy), alert);
                gtk_widget_show(alert);
                g_error_free(error);
            }
            g_clear_object(&file);
        }
        g_object_unref(chooser);
    }), nullptr);
    gtk_native_dialog_show(GTK_NATIVE_DIALOG(dialog));
}

std::string menuPath(std::string_view path)
{
    std::string installed = NITLINK_MENU_DIR + std::string(path);
    return g_file_test(installed.c_str(), G_FILE_TEST_IS_REGULAR)
        ? installed : NITLINK_BUILD_MENU_DIR + std::string(path);
}

void serveMenuResource(WebKitURISchemeRequest* request, gpointer)
{
    const std::string_view path = webkit_uri_scheme_request_get_path(request);
    const char* mime = nullptr;
    if (path == "/nitlink-menu.html")
        mime = "text/html; charset=utf-8";
    else if (path == "/assets/menu/menu.js" || path == "/locales/en-US.js" ||
             path == "/locales/zh-CN.js" || path == "/locales/zh-TW.js" ||
             path == "/locales/ko-KR.js" || path == "/locales/de-DE.js" || path == "/locales/tr-TR.js")
        mime = "application/javascript; charset=utf-8";
    else if (path == "/assets/menu/Archivo-400.ttf" || path == "/assets/menu/Archivo-500.ttf" ||
             path == "/assets/menu/Archivo-600.ttf")
        mime = "font/ttf";
    else if (path == "/assets/menu/kofi-cup.png")
        mime = "image/png";

    GError* error = nullptr;
    char* bytes = nullptr;
    gsize size = 0;
    if (mime && g_file_get_contents(menuPath(path).c_str(), &bytes, &size, &error)) {
        auto* stream = g_memory_input_stream_new_from_data(bytes, size, g_free);
        webkit_uri_scheme_request_finish(request, stream, size, mime);
        g_object_unref(stream);
    } else {
        if (!error)
            error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Unknown NitLink settings resource");
        webkit_uri_scheme_request_finish_error(request, error);
        g_error_free(error);
    }
}

void Viewer::closeSettings()
{
    gtk_widget_hide(GTK_WIDGET(settingsView));
    resizeHdr();
    updateCursor();
    gtk_widget_grab_focus(canvas);
}

void Viewer::toggleSettings()
{
    if (settingsView && gtk_widget_get_visible(GTK_WIDGET(settingsView))) {
        closeSettings();
        return;
    }
    if (!settingsView) {
        char* script = nullptr;
        GError* error = nullptr;
        if (!g_file_get_contents(menuPath("/linux-menu.js").c_str(), &script, nullptr, &error)) {
            auto* alert = gtk_message_dialog_new(GTK_WINDOW(window), GTK_DIALOG_DESTROY_WITH_PARENT,
                GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "NitLink settings could not load: %s", error->message);
            g_signal_connect_swapped(alert, "response", G_CALLBACK(gtk_widget_destroy), alert);
            gtk_widget_show(alert);
            g_error_free(error);
            return;
        }
        Text bootstrap(script, g_free);
        auto* content = webkit_user_content_manager_new();
        const char* allowList[] = {menuUri, nullptr};
        auto* userScript = webkit_user_script_new(bootstrap.get(), WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
            WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, allowList, nullptr);
        webkit_user_content_manager_add_script(content, userScript);
        webkit_user_script_unref(userScript);
        g_signal_connect(content, "script-message-received::nitlink",
            G_CALLBACK(+[](WebKitUserContentManager*, WebKitJavascriptResult* result, Viewer* self) {
                self->handleMessage(webkit_javascript_result_get_js_value(result));
            }), this);
        webkit_user_content_manager_register_script_message_handler(content, "nitlink");

        settingsView = WEBKIT_WEB_VIEW(webkit_web_view_new_with_user_content_manager(content));
        g_object_unref(content);
        auto* context = webkit_web_view_get_context(settingsView);
        static bool registered = false;
        if (!registered) {
            webkit_web_context_register_uri_scheme(context, "nitlink", serveMenuResource, nullptr, nullptr);
            auto* security = webkit_web_context_get_security_manager(context);
            webkit_security_manager_register_uri_scheme_as_secure(security, "nitlink");
            registered = true;
        }
        auto* settings = webkit_web_view_get_settings(settingsView);
        webkit_settings_set_enable_html5_local_storage(settings, FALSE);
        const GdkRGBA background = {0.125, 0.125, 0.125, 0.0};
        webkit_web_view_set_background_color(settingsView, &background);
        g_signal_connect(settingsView, "decide-policy",
            G_CALLBACK(+[](WebKitWebView*, WebKitPolicyDecision* decision, WebKitPolicyDecisionType type, Viewer* self) -> gboolean {
                if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE)
                    return FALSE;
                auto* action = webkit_navigation_policy_decision_get_navigation_action(
                    WEBKIT_NAVIGATION_POLICY_DECISION(decision));
                const char* uri = webkit_uri_request_get_uri(webkit_navigation_action_get_request(action));
                if (g_strcmp0(uri, menuUri) == 0 && type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION)
                    return FALSE;
                webkit_policy_decision_ignore(decision);
                if (g_str_has_prefix(uri, "https://") &&
                    webkit_navigation_action_get_navigation_type(action) == WEBKIT_NAVIGATION_TYPE_LINK_CLICKED) {
                    gtk_show_uri_on_window(GTK_WINDOW(self->window), uri, GDK_CURRENT_TIME, nullptr);
                }
                return TRUE;
            }), this);
        auto* sidebar = GTK_WIDGET(settingsView);
        gtk_widget_set_no_show_all(sidebar, TRUE);
        gtk_overlay_add_overlay(GTK_OVERLAY(overlay), sidebar);
        webkit_web_view_load_uri(settingsView, menuUri);
    }
    gtk_widget_show(GTK_WIDGET(settingsView));
    resizeHdr();
    updateCursor();
    gtk_widget_grab_focus(GTK_WIDGET(settingsView));
    updateSettings();
}

void Viewer::handleMessage(JSCValue* message)
{
    if (!settingsView || g_strcmp0(webkit_web_view_get_uri(settingsView), menuUri) != 0 ||
        !jsc_value_is_object(message))
        return;
    JSCValue* actionValue = jsc_value_object_get_property(message, "action");
    Text actionText(jsc_value_is_string(actionValue) ? jsc_value_to_string(actionValue) : nullptr, g_free);
    g_object_unref(actionValue);
    if (!actionText)
        return;
    const std::string_view action(actionText.get());
    JSCValue* value = jsc_value_object_get_property(message, "value");
    if (action == "linuxReady") {
        settingsReady = true;
        updateSettings();
    } else if (action == "refreshDevices") {
        refresh();
    } else if (action == "selectVideo" || action == "selectAudio") {
        Text id(jsc_value_is_string(value) ? jsc_value_to_string(value) : nullptr, g_free);
        const auto& choices = action == "selectVideo" ? videoChoices : audioChoices;
        const auto selected = std::find_if(choices.begin(), choices.end(),
            [&](const Choice& choice) { return id && choice.id == id.get(); });
        if (id && selected != choices.end()) {
            if (action == "selectVideo") {
                const auto device = std::find_if(devices.begin(), devices.end(),
                    [&](const Device& item) { return item.path == selected->id; });
                if (device != devices.end()) {
                    rememberVideo(*device);
                    scheduleSave();
                    applyCaptureSelection();
                }
            } else {
                audioSelection = selected->id;
                audioDiscoveryRetries = 0;
                selectAudio();
                scheduleSave();
            }
        }
    } else if (action == "selectMode" && jsc_value_is_string(value)) {
        Text id(jsc_value_to_string(value), g_free);
        for (int i = 0; i < static_cast<int>(std::size(modes)); ++i) {
            if (std::to_string(i) == id.get()) {
                mode = i;
                scheduleSave();
                startVideo();
                break;
            }
        }
    } else if (action == "toggleLowLatency" && jsc_value_is_boolean(value)) {
        setLowLatency(jsc_value_to_boolean(value));
#ifdef NITLINK_WAYLAND_TEARING
    } else if (action == "toggleVSync" && tearingControl && jsc_value_is_boolean(value)) {
        vsync = jsc_value_to_boolean(value);
        updatePresentationHint();
        queuePreviewDraw();
        scheduleSave();
        updateSettings();
#endif
    } else if (action == "cyclePresentPacing" && !hdrSink) {
        pacing = (pacing + 1) % std::size(pacingModes);
        frameReady();
        scheduleSave();
        updateSettings();
    } else if (action == "setAudioDrift" && jsc_value_is_boolean(value)) {
        const bool enabled = jsc_value_to_boolean(value);
        if (audioDrift != enabled) {
            audioDrift = enabled;
            scheduleSave();
            if (audio.element)
                startAudio();
            else
                updateSettings();
        }
    } else if (action == "audioDiagnostics" && jsc_value_is_boolean(value)) {
        audioDiagnostics = jsc_value_to_boolean(value);
        if (audioDiagnostics)
            updateSettings();
    } else if (action == "audioDiagnosticsRefresh" && audioDiagnostics) {
        updateSettings();
    } else if (action == "cycleAspect") {
        cycleAspect();
    } else if (action == "chooseNoSignalImage" && customNoSignal) {
        chooseNoSignalImage();
    } else if (action == "cycleNoSignalMode" || action == "cycleNoSignalFit" ||
               action == "cycleNoSignalDimImage" || action == "clearNoSignalImage") {
        if (action == "cycleNoSignalMode") {
            customNoSignal = !customNoSignal;
            if (customNoSignal && !noSignalImage)
                noSignalImage = loadNoSignalImage(noSignalPath);
        } else if (action == "cycleNoSignalFit") {
            noSignalFit = (noSignalFit + 1) % std::size(noSignalFits);
        } else if (action == "cycleNoSignalDimImage") {
            dimNoSignal = !dimNoSignal;
        } else {
            noSignalPath.clear();
            noSignalImage.reset();
        }
        scheduleSave();
        queuePreviewDraw();
        updateSettings();
    } else if (action == "toggleHidePcCursor" && jsc_value_is_boolean(value)) {
        hideCursor = jsc_value_to_boolean(value);
        scheduleSave();
        updateSettings();
    } else if (action == "togglePreventSleep" && jsc_value_is_boolean(value)) {
        preventSleep = jsc_value_to_boolean(value);
        updateSleepInhibition();
        scheduleSave();
        updateSettings();
    } else if (action == "cyclePanelSide") {
        panelLeft = !panelLeft;
        gtk_widget_queue_resize(overlay);
        resizeHdr();
        scheduleSave();
        updateSettings();
    } else if (action == "setLanguage" && jsc_value_is_string(value)) {
        Text selected(jsc_value_to_string(value), g_free);
        if (std::find(std::begin(languages), std::end(languages), selected.get()) != std::end(languages)) {
            language = selected.get();
            scheduleSave();
            updateSettings();
        }
    } else if (action == "toggleHDR" && jsc_value_is_boolean(value)) {
        setHdrPreference(jsc_value_to_boolean(value));
    } else if (action == "setAdaptiveSyncHint" && jsc_value_is_boolean(value)) {
        adaptiveSyncHint = jsc_value_to_boolean(value);
        updateSettings();
        scheduleSave();
    } else if (action == "toggleMute" && jsc_value_is_boolean(value)) {
        muted = jsc_value_to_boolean(value);
        scheduleSave();
        setVolume();
        updateSettings();
    } else if (action == "setVolume" && jsc_value_is_number(value)) {
        const double gain = jsc_value_to_double(value);
        if (gain >= 0.0 && gain <= 1.0) {
            volume = gain;
            scheduleSave();
            setVolume();
        }
    } else if ((action == "setAudioFifoMs" || action == "setAudioRenderMs") && jsc_value_is_number(value)) {
        const double ms = jsc_value_to_double(value);
        if (ms >= 20 && ms <= 100 && ms == static_cast<int>(ms)) {
            auto& buffer = action == "setAudioFifoMs" ? audioCaptureBuffer : audioPlaybackBuffer;
            if (buffer != static_cast<int>(ms)) {
                buffer = static_cast<int>(ms);
                scheduleSave();
                if (audio.element)
                    startAudio();
                else
                    updateSettings();
            }
        }
    } else if (action == "screenshot") {
        screenshot();
    } else if (action == "togglePiP") {
        togglePictureInPicture();
    } else if (action == "setPiPOpacity" && jsc_value_is_number(value)) {
        const double opacity = jsc_value_to_double(value);
        if (opacity >= 0.1 && opacity <= 1.0) {
            pipOpacity = opacity;
            if (pipWindow)
                gtk_widget_set_opacity(pipWindow, pipOpacity);
            scheduleSave();
        }
    } else if (action == "fullscreen") {
        closeSettings();
        toggleFullscreen();
    }
    g_object_unref(value);
}

void Viewer::updateSettings()
{
    updateContentHint();
    updateCursor();
    gtk_label_set_text(GTK_LABEL(status), videoStatus.c_str());
    gtk_widget_set_visible(status, !newestFrame && !hdrFrame);
    if (!settingsReady || !gtk_widget_get_visible(GTK_WIDGET(settingsView)))
        return;

    JsonBuilder* json = json_builder_new();
    json_builder_begin_object(json);
    json_builder_set_member_name(json, "state");
    json_builder_begin_object(json);
    const auto text = [json](const char* key, const std::string& value) {
        json_builder_set_member_name(json, key);
        json_builder_add_string_value(json, value.c_str());
    };
    const auto boolean = [json](const char* key, bool value) {
        json_builder_set_member_name(json, key);
        json_builder_add_boolean_value(json, value);
    };
    const auto integer = [json](const char* key, int value) {
        json_builder_set_member_name(json, key);
        json_builder_add_int_value(json, value);
    };
    const auto choices = [json, &text](const char* key, const std::vector<Choice>& list) {
        json_builder_set_member_name(json, key);
        json_builder_begin_array(json);
        for (const auto& choice : list) {
            json_builder_begin_object(json);
            text("id", choice.id);
            text("label", choice.label);
            json_builder_end_object(json);
        }
        json_builder_end_array(json);
    };
    choices("videoDevices", videoChoices);
    choices("audioDevices", audioChoices);
    std::vector<Choice> modeChoices;
    for (int i = 0; i < static_cast<int>(std::size(modes)); ++i)
        modeChoices.push_back({std::to_string(i), modes[i].label});
    choices("modes", modeChoices);
    text("videoDevice", videoDevice);
    text("audioDevice", audioSelection);
    text("mode", std::to_string(mode));
    text("videoStatus", hdrNotice.empty() ? videoStatus : hdrNotice);
    text("audioStatus", audioStatus);
    text("latencyText", lowLatency ? "Low" : "Clocked");
    text("linkText", "V4L2");
    text("presentPacing", pacingModes[pacing].data());
    text("aspectRatio", aspectPresets[aspect].label);
    text("panelSide", panelLeft ? "Left" : "Right");
    text("locale", language);
    text("languagePreference", language);
    text("noSignalMode", customNoSignal ? "image" : "default");
    text("noSignalFit", noSignalFits[noSignalFit]);
    Text imageName(g_path_get_basename(noSignalPath.c_str()), g_free);
    text("noSignalImage", noSignalPath.empty() ? "" : imageName.get());
    text("negotiatedFormat", resolutionFormat);
    boolean("lowLatency", lowLatency);
    boolean("pacingAvailable", !hdrSink);
    boolean("vsync", vsync);
#ifdef NITLINK_WAYLAND_TEARING
    boolean("vsyncAvailable", tearingControl != nullptr);
#else
    boolean("vsyncAvailable", false);
#endif
    boolean("audioDrift", audioDrift);
    boolean("hidePcCursorDuringGameplay", hideCursor);
    boolean("preventSleep", preventSleep);
    boolean("sleepInhibited", sleepInhibitor != 0);
    boolean("noSignalImageAvailable", static_cast<bool>(noSignalImage));
    boolean("noSignalDimImage", dimNoSignal);
    boolean("pipOpen", pipWindow != nullptr);
    boolean("pipAvailable", !hdrSink);
    boolean("hdrEnabled", preferHdr);
    boolean("adaptiveSyncHint", adaptiveSyncHint);
    boolean("adaptiveSyncHintAvailable", contentType != nullptr);
    boolean("audioMuted", muted);
    boolean("hasFrame", static_cast<bool>(newestFrame));
    integer("negotiatedWidth", videoInfo.width);
    integer("negotiatedHeight", videoInfo.height);
    integer("negotiatedFpsNumerator", videoInfo.fps_n);
    integer("negotiatedFpsDenominator", videoInfo.fps_d);
    integer("audioFifoMs", audioCaptureBuffer);
    integer("audioRenderMs", audioPlaybackBuffer);
    if (audioDiagnostics && audio.element) {
        auto input = audio.child("input");
        gint64 bufferTime = -1;
        gint64 latencyTime = -1;
        g_object_get(input.get(), "actual-buffer-time", &bufferTime, "actual-latency-time", &latencyTime, nullptr);
        integer("pulseCaptureBufferUs", bufferTime >= 0 ? std::min<gint64>(bufferTime, G_MAXINT) : -1);
        integer("pulseCapturePeriodUs", latencyTime >= 0 ? std::min<gint64>(latencyTime, G_MAXINT) : -1);
        auto* query = gst_query_new_latency();
        if (gst_element_query(audio.element.get(), query)) {
            GstClockTime latency;
            gst_query_parse_latency(query, nullptr, &latency, nullptr);
            if (GST_CLOCK_TIME_IS_VALID(latency))
                integer("pulsePipelineLatencyUs", std::min<GstClockTime>(latency / GST_USECOND, G_MAXINT));
        }
        gst_query_unref(query);
    }
    json_builder_set_member_name(json, "volume");
    json_builder_add_double_value(json, volume);
    json_builder_set_member_name(json, "pipOpacity");
    json_builder_add_double_value(json, pipOpacity);
    json_builder_end_object(json);
    json_builder_end_object(json);

    JsonNode* root = json_builder_get_root(json);
    Text payload(json_to_string(root, FALSE), g_free);
    json_node_unref(root);
    g_object_unref(json);
    const auto script = std::string("window.nitlinkReceive(") + payload.get() + ");";
    webkit_web_view_evaluate_javascript(settingsView, script.c_str(), script.size(),
        nullptr, nullptr, nullptr, nullptr, nullptr);
}

void Viewer::cycleAspect()
{
    aspect = (aspect + 1) % std::size(aspectPresets);
    queuePreviewDraw();
    scheduleSave();
    updateSettings();
}

void Viewer::updateCursor()
{
    auto* surface = gtk_widget_get_window(canvas);
    if (!surface)
        return;
    const bool settingsVisible = settingsView && gtk_widget_get_visible(GTK_WIDGET(settingsView));
    GdkCursor* cursor = nullptr;
    if (hideCursor && !settingsVisible && (newestFrame || hdrFrame))
        cursor = gdk_cursor_new_for_display(gdk_window_get_display(surface), GDK_BLANK_CURSOR);
    gdk_window_set_cursor(surface, cursor);
    if (cursor)
        g_object_unref(cursor);
}

void Viewer::updateSleepInhibition()
{
    if (preventSleep && !sleepInhibitor) {
        sleepInhibitor = gtk_application_inhibit(application, GTK_WINDOW(window),
            static_cast<GtkApplicationInhibitFlags>(GTK_APPLICATION_INHIBIT_IDLE | GTK_APPLICATION_INHIBIT_SUSPEND),
            "NitLink capture preview");
    } else if (!preventSleep && sleepInhibitor) {
        gtk_application_uninhibit(application, sleepInhibitor);
        sleepInhibitor = 0;
    }
}

void Viewer::toggleFullscreen()
{
    if (fullscreen)
        gtk_window_unfullscreen(GTK_WINDOW(window));
    else
        gtk_window_fullscreen(GTK_WINDOW(window));
}

void Viewer::togglePictureInPicture()
{
    if (pipWindow) {
        gtk_widget_destroy(pipWindow);
        return;
    }
    if (hdrSink)
        return;

    pipWindow = gtk_application_window_new(application);
    gtk_window_set_title(GTK_WINDOW(pipWindow), "NitLink – Picture-in-picture");
    gtk_window_set_default_size(GTK_WINDOW(pipWindow), 480, 270);
    gtk_window_set_keep_above(GTK_WINDOW(pipWindow), TRUE);
    if (auto* visual = gdk_screen_get_rgba_visual(gtk_widget_get_screen(pipWindow)))
        gtk_widget_set_visual(pipWindow, visual);
    gtk_widget_set_opacity(pipWindow, pipOpacity);
    pipCanvas = gtk_drawing_area_new();
    gtk_container_add(GTK_CONTAINER(pipWindow), pipCanvas);
    g_signal_connect(pipCanvas, "draw", G_CALLBACK(+[](GtkWidget* target, cairo_t* cr, Viewer* self) -> gboolean {
        self->draw(target, cr);
        return TRUE;
    }), this);
    g_signal_connect(pipWindow, "key-press-event",
        G_CALLBACK(+[](GtkWidget* widget, GdkEventKey* event, Viewer*) -> gboolean {
            if (event->keyval != GDK_KEY_Escape &&
                !(event->keyval == GDK_KEY_o && (event->state & GDK_MOD1_MASK)))
                return FALSE;
            gtk_widget_destroy(widget);
            return TRUE;
        }), this);
    g_signal_connect(pipWindow, "destroy", G_CALLBACK(+[](GtkWidget*, Viewer* self) {
        self->pipCanvas = nullptr;
        self->pipWindow = nullptr;
        self->updateSettings();
    }), this);
    gtk_widget_show_all(pipWindow);
    updateSettings();
}

} // namespace

int main(int argc, char** argv)
{
    GtkApplication* app = gtk_application_new(appId, G_APPLICATION_DEFAULT_FLAGS);
    g_application_add_option_group(G_APPLICATION(app), gst_init_get_option_group());
    g_signal_connect(app, "activate", G_CALLBACK(+[](GtkApplication* application, gpointer) {
        if (GtkWindow* previous = gtk_application_get_active_window(application))
            gtk_window_present(previous);
        else
            new Viewer(application);
    }), nullptr);
    const int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return status;
}

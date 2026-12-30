#pragma once

#include "panels/comfy/FramingEditor.h"

#include <QDialog>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <vector>

class QComboBox;
class QLabel;
class QPushButton;
class QSlider;

namespace rt {

class VideoFrameGrabber;
class FramingPane;

// Draft edits have local undo/redo. Done commits them together to project history.
class ShotLookDialog : public QDialog
{
public:
    struct Video {
        std::string path;
        QString name;
    };
    struct Line {
        std::string key;
        QString title, dialogue;
        DirectShotType type;
        double start, end;
    };
    ShotLookDialog(std::vector<Video> videos, int initial, std::optional<Line> line,
                   const ShowPipelineState& state, const QImage& background,
                   VideoFrameGrabber* frames, QWidget* parent);
    std::function<void(const std::string&)> recordingSelected;
    const std::string& selectedFile() const { return m_videos[m_index].path; }
    const DirectRecordingState& resultFraming() const { return m_state.direct; }

private:
    void selectRecording(int index);
    void showFrameAt(double seconds);
    void refresh();
    void edit(FramingPane* pane, const ShotFraming& framing);
    void reset(FramingPane* pane);
    void copyToVideos();
    bool eventFilter(QObject* watched, QEvent* event) override;
    void remember(FramingPane* pane);
    void moveHistory(bool redo);
    void updateHistoryButtons();

    // A recording change may include a copy to several files. Never snapshot
    // the full script, its renders, or any images for a framing edit.
    struct Step {
        int index{};
        bool side{}, close{}, copy{};
        std::map<std::string,RecordingLooks> recordings;
        std::optional<ShotFraming> line;
        int height{};
    };
    std::deque<Step> m_undo, m_redo;
    bool m_gestureRecorded{};
    QComboBox* m_picker{};
    QPushButton *m_undoButton{}, *m_redoButton{};

    std::vector<Video> m_videos;
    int m_index{};
    std::optional<Line> m_line;
    ShowPipelineState m_state;
    QImage m_background, m_image;
    QSize m_size;
    VideoFrameGrabber* m_frames;
    FramingPane *m_first{}, *m_close{};
    QPushButton *m_copy{}, *m_done{};
    QLabel *m_time{}, *m_status{};
    QSlider* m_scrub{};
    double m_start{}, m_end{};
    int m_request{};
};

} // namespace rt

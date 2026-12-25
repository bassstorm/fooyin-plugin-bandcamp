#include "bandcampurldialog.h"

#include <QCheckBox>
#include <QDialogButtonBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QtTest>

using namespace Qt::StringLiterals;
using namespace Fooyin::Bandcamp;

namespace {
constexpr const char* AlbumUrl = "https://artist.bandcamp.com/album/name";

QCheckBox* allowIncompleteAlbumsBox(BandcampUrlDialog& dialog)
{
    const auto boxes = dialog.findChildren<QCheckBox*>();
    for(QCheckBox* box : boxes) {
        if(box->text() == u"Allow incomplete albums"_s) {
            return box;
        }
    }
    return nullptr;
}
} // namespace

class UrlDialogTests : public QObject
{
    Q_OBJECT

private slots:
    void incompleteAlbumsAreStrictUnlessChecked()
    {
        BandcampUrlDialog dialog;
        auto* input = dialog.findChild<QPlainTextEdit*>();
        auto* box   = allowIncompleteAlbumsBox(dialog);
        QVERIFY(input);
        QVERIFY(box);
        QVERIFY2(!box->isChecked(), "Allowing incomplete albums must stay opt-in.");
        QVERIFY(!box->toolTip().isEmpty());

        input->setPlainText(AlbumUrl);

        QSignalSpy spy(&dialog, &BandcampUrlDialog::urlsSubmitted);
        QVERIFY(spy.isValid());
        clickOk(dialog);
        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.at(0).at(2).value<BandcampAlbumAdmissionMode>(), BandcampAlbumAdmissionMode::Strict);
    }

    void checkedBoxSelectsRelaxedAdmission()
    {
        BandcampUrlDialog dialog;
        auto* input = dialog.findChild<QPlainTextEdit*>();
        auto* box   = allowIncompleteAlbumsBox(dialog);
        QVERIFY(input);
        QVERIFY(box);

        input->setPlainText(AlbumUrl);
        box->setChecked(true);

        QSignalSpy spy(&dialog, &BandcampUrlDialog::urlsSubmitted);
        QVERIFY(spy.isValid());
        clickOk(dialog);
        QCOMPARE(spy.count(), 1);
        QCOMPARE(spy.at(0).at(2).value<BandcampAlbumAdmissionMode>(), BandcampAlbumAdmissionMode::Relaxed);
    }

private:
    static void clickOk(BandcampUrlDialog& dialog)
    {
        auto* ok = dialog.findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok);
        QVERIFY(ok);
        QVERIFY(ok->isEnabled());
        ok->click();
    }
};

QTEST_MAIN(UrlDialogTests)
#include "bandcampurldialogtests.moc"

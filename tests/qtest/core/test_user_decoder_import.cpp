#include <QTest>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include "pv/utility/path.h"

class TestUserDecoderImport : public QObject {
    Q_OBJECT

    static bool writeFile(const QString &path, const QByteArray &data)
    {
        QFile file(path);
        return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
    }

    static QByteArray readFile(const QString &path)
    {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }

private slots:
    void importsNestedFiles()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QDir root(temp.path());
        QVERIFY(root.mkpath("external/foo/resources"));
        QVERIFY(root.mkdir("userdecoders"));
        const QString src = root.filePath("external/foo");
        const QString dst = root.filePath("userdecoders/foo");
        QVERIFY(writeFile(src + "/__init__.py", "from .pd import Decoder"));
        QVERIFY(writeFile(src + "/pd.py", "decoder"));
        QVERIFY(writeFile(src + "/resources/table.txt", "table"));
        QVERIFY(pv::path::CopyDirectory(src, dst));
        QCOMPARE(readFile(dst + "/__init__.py"), QByteArray("from .pd import Decoder"));
        QCOMPARE(readFile(dst + "/pd.py"), QByteArray("decoder"));
        QCOMPARE(readFile(dst + "/resources/table.txt"), QByteArray("table"));
        QCOMPARE(readFile(src + "/pd.py"), QByteArray("decoder"));
    }

    void rejectsRecursiveCopy()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QDir root(temp.path());
        QVERIFY(root.mkdir("userdecoders"));
        const QString src = root.filePath("userdecoders");
        const QString dst = src + "/userdecoders";
        QVERIFY(!pv::path::CopyDirectory(src, dst));
        QVERIFY(!QFileInfo::exists(dst));
        QVERIFY(!pv::path::CopyDirectory(temp.path(), src + "/parent"));
        QVERIFY(!QFileInfo::exists(src + "/parent"));
        QVERIFY(!pv::path::CopyDirectory(src + "/../userdecoders", dst));
        QVERIFY(!QFileInfo::exists(dst));
#ifdef Q_OS_WIN
        QVERIFY(!pv::path::CopyDirectory(src, root.filePath("USERDECODERS/userdecoders")));
        QVERIFY(!QFileInfo::exists(dst));
#endif
    }

    void rejectsSameDirectory()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QString src = temp.path();
        QVERIFY(writeFile(src + "/pd.py", "original"));
        QVERIFY(!pv::path::CopyDirectory(src, src));
        QCOMPARE(readFile(src + "/pd.py"), QByteArray("original"));
    }

    void rejectsExistingDestination()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QDir root(temp.path());
        QVERIFY(root.mkdir("foo"));
        QVERIFY(root.mkdir("installed"));
        const QString src = root.filePath("foo");
        const QString dst = root.filePath("installed");
        QVERIFY(writeFile(src + "/pd.py", "new"));
        QVERIFY(writeFile(dst + "/pd.py", "original"));
        QVERIFY(!pv::path::CopyDirectory(src, dst));
        QCOMPARE(readFile(dst + "/pd.py"), QByteArray("original"));
    }

    void allowsSiblingWithSamePrefix()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QDir root(temp.path());
        QVERIFY(root.mkdir("foo"));
        const QString src = root.filePath("foo");
        const QString dst = root.filePath("foobar");
        QVERIFY(writeFile(src + "/pd.py", "data"));
        QVERIFY(pv::path::CopyDirectory(src, dst));
        QCOMPARE(readFile(dst + "/pd.py"), QByteArray("data"));
    }

    void rejectsMissingSource()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QDir root(temp.path());
        const QString dst = root.filePath("dst");
        QVERIFY(!pv::path::CopyDirectory(root.filePath("missing"), dst));
        QVERIFY(!QFileInfo::exists(dst));
    }

    void rejectsLinksAndCleansPartialCopy()
    {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QDir root(temp.path());
        QVERIFY(root.mkdir("src"));
        const QString src = root.filePath("src");
        const QString dst = root.filePath("dst");
        QVERIFY(writeFile(src + "/a.py", "data"));
#ifdef Q_OS_WIN
        const QString link = src + "/z.lnk";
#else
        const QString link = src + "/z";
#endif
        if (!QFile::link(src + "/a.py", link) || !QFileInfo(link).isSymLink())
            QSKIP("File links unavailable on this filesystem");
        QVERIFY(!pv::path::CopyDirectory(src, dst));
        QVERIFY(!QFileInfo::exists(dst));
        QCOMPARE(readFile(src + "/a.py"), QByteArray("data"));
    }
};

QTEST_GUILESS_MAIN(TestUserDecoderImport)
#include "test_user_decoder_import.moc"

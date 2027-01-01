/* Only for moc (CI, .ci/build-pandora-gl.sh): its output's qt_pluginMetaData, the plugin's binary
   JSON metadata, becomes qportux_meta.h for guest/src/qportux.cpp. */
#include <QtCore/QObject>
class PortuxMeta : public QObject
{
    Q_OBJECT
    Q_PLUGIN_METADATA(IID "org.qt-project.Qt.QPA.QPlatformIntegrationFactoryInterface.5.3" FILE "qportux.json")
};

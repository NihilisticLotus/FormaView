#include "formaview/image_requests.hpp"
#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QFile>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QLocalSocket>
#include <iostream>

int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  QJsonObject result;
  try {
    const auto arguments = app.arguments();
    if (arguments.size() != 3 ||
        (arguments[1] != "--scope" && arguments[1] != "--endpoint"))
      throw formaview::skeletal::Failure(
          formaview::ErrorCode::InvalidArgument,
          "Usage: formaview_image_cli --scope EXPLICIT_SCOPE_JSON or "
          "--endpoint LOCAL_NAME; one "
          "versioned request on stdin");
    QJsonParseError parse{};
    std::string line;
    for (char c; std::cin.get(c) && c != '\n';) {
      if (line.size() >= 1024 * 1024)
        throw formaview::skeletal::Failure(formaview::ErrorCode::ResourceLimit,
                                           "Request exceeds one MiB");
      line += c;
    }
    const auto request =
        QJsonDocument::fromJson(QByteArray::fromStdString(line), &parse);
    if (parse.error != QJsonParseError::NoError || !request.isObject())
      throw formaview::skeletal::Failure(formaview::ErrorCode::InvalidArgument,
                                         "Invalid request JSON");
    if (arguments[1] == "--endpoint") {
      QLocalSocket socket;
      socket.connectToServer(arguments[2]);
      if (!socket.waitForConnected(3000))
        throw formaview::skeletal::Failure(formaview::ErrorCode::Io,
                                           "Cannot connect to image service");
      const auto bytes = request.toJson(QJsonDocument::Compact) + '\n';
      if (socket.write(bytes) != bytes.size())
        throw formaview::skeletal::Failure(formaview::ErrorCode::Io,
                                           "Cannot send service request");
      const QDeadlineTimer sendDeadline(3000);
      while (socket.bytesToWrite() > 0) {
        // A fast peer may reply and close before Qt observes write completion.
        // A false wait result alone does not mean that the request was lost.
        // Never resend: read and validate the one response already received.
        if (!socket.waitForBytesWritten(sendDeadline.remainingTime())) {
          if (socket.bytesToWrite() == 0 || socket.canReadLine()) break;
          throw formaview::skeletal::Failure(formaview::ErrorCode::Io,
                                             "Cannot send service request");
        }
      }
      QByteArray response;
      constexpr qsizetype maxPayloadBytes = 4 * 1024 * 1024;
      socket.setReadBufferSize(maxPayloadBytes + 2);
      bool complete = false;
      while (!complete) {
        if (!socket.bytesAvailable() && !socket.waitForReadyRead(300000) &&
            !socket.bytesAvailable())
          throw formaview::skeletal::Failure(formaview::ErrorCode::Io,
                                             "Service response interrupted");
        const auto block = socket.read(64 * 1024);
        response += block;
        complete = block.contains('\n');
        auto payloadSize = response.size();
        if (response.endsWith("\r\n"))
          payloadSize -= 2;
        else if (response.endsWith('\n') || (!complete && response.endsWith('\r')))
          --payloadSize; // A final CR may be the first byte of a split CRLF.
        if (payloadSize > maxPayloadBytes)
          throw formaview::skeletal::Failure(
              formaview::ErrorCode::ResourceLimit,
              "Service response exceeds four MiB");
      }
      const auto reply = QJsonDocument::fromJson(response, &parse);
      if (parse.error != QJsonParseError::NoError || !reply.isObject())
        throw formaview::skeletal::Failure(formaview::ErrorCode::Io,
                                           "Invalid service response");
      result = reply.object();
    } else {
      QFile config(arguments[2]);
      if (!config.open(QIODevice::ReadOnly) || config.size() > 1024 * 1024)
        throw formaview::skeletal::Failure(
            formaview::ErrorCode::Io,
            "Cannot read bounded scope configuration");
      const auto policy = QJsonDocument::fromJson(config.readAll(), &parse);
      if (parse.error != QJsonParseError::NoError || !policy.isObject())
        throw formaview::skeletal::Failure(
            formaview::ErrorCode::InvalidArgument, "Invalid scope JSON");
      result = formaview::imaging::execute_image_request(
          request.object(),
          formaview::imaging::parse_image_scope(policy.object()));
    }
  } catch (const formaview::skeletal::Failure &error) {
    result = formaview::imaging::image_error_json(error);
  } catch (const std::exception &error) {
    result = formaview::imaging::image_error_json(formaview::skeletal::Failure(
        formaview::ErrorCode::Internal, error.what()));
  }
  std::cout << QJsonDocument(result).toJson(QJsonDocument::Compact).constData()
            << '\n';
  return result.contains("error") ? 1 : 0;
}

#include <gtest/gtest.h>
#include <cstring>

#include "Application/UseCases/ChatUseCase.hpp"
#include "Domain/ChatroomRepositoryHandler.hpp"
#include "Domain/ChatroomSequenceHandler.hpp"
#include "Domain/UserRepositoryHandler.hpp"
#include "Domain/UserAggregateStore.hpp"
#include "Domain/Messages/ChatMessage.hpp"
#include "ServerTime.hpp"
#include "TestFakes.hpp"

namespace {

const std::string kRoomIdHex = std::string(32, 'a');
const std::string kSenderUid = std::string(28, 's');
const socket_t kSenderSocket = 222;
const std::string kRecipientUid = std::string(28, 'r');
const socket_t kRecipientSocket = 333;

class ChatUseCaseTest : public ::testing::Test {
protected:
    void SetUp() override {
        fake_delivery = std::make_shared<FakeMessageSender>();
        fake_chatroom_repo = std::make_shared<FakeChatroomRepository>();
        fake_user_repo = std::make_shared<FakeUserRepository>();
        fake_message_repo = std::make_shared<FakeMessageRepository>();
        fake_redis = std::make_shared<FakeRedisAdapter>();

        chatroom_repository_handler = std::make_shared<ChatroomRepositoryHandler>(
            fake_chatroom_repo, fake_user_repo, fake_message_repo, /*max_user_num_in_chatroom=*/100);
        chatroom_sequence_handler = std::make_shared<ChatroomSequenceHandler>(fake_redis);

        user_store = std::make_shared<UserAggregateStore>();
        server_time = std::make_shared<ServerTime>();
        user_repository_handler = std::make_shared<UserRepositoryHandler>(user_store, fake_user_repo, server_time);

        fake_delayed_runner = std::make_shared<FakeDelayedTaskRunner>();
        service = std::make_shared<ChatUseCase>(
            fake_delivery, user_repository_handler, chatroom_repository_handler, chatroom_sequence_handler,
            fake_delayed_runner, /*max_resend_count=*/3);

        sockaddr_in dummy_addr{};
        std::memset(&dummy_addr, 0, sizeof(dummy_addr));
        user_repository_handler->add_user(kSenderSocket, nullptr, dummy_addr, "127.0.0.1");
        user_repository_handler->update_user_info(kSenderSocket, kSenderUid, "sender", "sender@example.com");

        fake_chatroom_repo->room_members[kRoomIdHex] = { kSenderUid, kRecipientUid };
    }

    // 受信者をオンライン(接続済み・uid紐付け済み)にする
    void connect_recipient() {
        sockaddr_in dummy_addr{};
        std::memset(&dummy_addr, 0, sizeof(dummy_addr));
        user_repository_handler->add_user(kRecipientSocket, nullptr, dummy_addr, "127.0.0.2");
        user_repository_handler->update_user_info(kRecipientSocket, kRecipientUid, "recipient", "recipient@example.com");
    }

    // 受信者に対して行われたP2P配信(=再送)の回数
    size_t resend_count_to_recipient() const {
        size_t count = 0;
        for (const auto& [message, uid] : fake_delivery->delivered_p2p) {
            if (uid == kRecipientUid) {
                count++;
            }
        }
        return count;
    }

    json build_chat_message_json(const std::string& room_id, const std::string& sender_uid, const std::string& content) {
        json request_json = build_common_fields_json("CHAT_MESSAGE", "corr-1");
        request_json["payload"]["room_id"] = room_id;
        request_json["payload"]["sender_uid"] = sender_uid;
        request_json["payload"]["content"] = content;
        request_json["payload"]["mention_ids"] = json::array();
        return request_json;
    }

    std::shared_ptr<FakeMessageSender> fake_delivery;
    std::shared_ptr<FakeChatroomRepository> fake_chatroom_repo;
    std::shared_ptr<FakeUserRepository> fake_user_repo;
    std::shared_ptr<FakeMessageRepository> fake_message_repo;
    std::shared_ptr<FakeRedisAdapter> fake_redis;
    std::shared_ptr<ChatroomRepositoryHandler> chatroom_repository_handler;
    std::shared_ptr<ChatroomSequenceHandler> chatroom_sequence_handler;
    std::shared_ptr<UserAggregateStore> user_store;
    std::shared_ptr<ServerTime> server_time;
    std::shared_ptr<UserRepositoryHandler> user_repository_handler;
    std::shared_ptr<FakeDelayedTaskRunner> fake_delayed_runner;
    std::shared_ptr<ChatUseCase> service;
};

} // namespace

TEST_F(ChatUseCaseTest, ValidMessageIsDeliveredAndAcknowledged)
{
    const json request = build_chat_message_json(kRoomIdHex, kSenderUid, "hello");

    const bool result = service->process_chat_message(request, kSenderSocket);

    EXPECT_TRUE(result);
    ASSERT_EQ(fake_delivery->delivered_to_room.size(), 1u);
    ASSERT_EQ(fake_delivery->delivered_p2p.size(), 1u); // ACK
    EXPECT_EQ(fake_delivery->delivered_p2p[0].second, kSenderUid);
    EXPECT_TRUE(fake_message_repo->last_insert_called);
}

TEST_F(ChatUseCaseTest, SpoofedSenderUidIsRejected)
{
    const std::string attacker_claimed_uid = std::string(28, 'z');
    const json request = build_chat_message_json(kRoomIdHex, attacker_claimed_uid, "hello");

    const bool result = service->process_chat_message(request, kSenderSocket);

    EXPECT_FALSE(result);
    EXPECT_TRUE(fake_delivery->delivered_to_room.empty());
}

TEST_F(ChatUseCaseTest, UnknownRoomFailsToSaveAndReturnsFalse)
{
    const std::string unknown_room = std::string(32, 'b');
    const json request = build_chat_message_json(unknown_room, kSenderUid, "hello");

    const bool result = service->process_chat_message(request, kSenderSocket);

    // 配信自体はdeliver_to_room(フェイクなので常に成功)するが、
    // chatroom_existsがfalseのためDB保存に失敗しfalseが返る
    EXPECT_FALSE(result);
}

TEST_F(ChatUseCaseTest, RoomSequenceAdvancesOnEachMessage)
{
    const json request1 = build_chat_message_json(kRoomIdHex, kSenderUid, "first");
    ASSERT_TRUE(service->process_chat_message(request1, kSenderSocket));

    const json request2 = build_chat_message_json(kRoomIdHex, kSenderUid, "second");
    ASSERT_TRUE(service->process_chat_message(request2, kSenderSocket));

    EXPECT_EQ(chatroom_sequence_handler->get_current_sequence(kRoomIdHex), 2u);
}

// 配信に失敗しても処理スレッドは待機せずに戻り、再送は予約だけされること。
// またACKの送信に失敗しても、メッセージはDBに保存されること
TEST_F(ChatUseCaseTest, DeliveryFailureSchedulesResendWithoutBlockingAndStillSaves)
{
    connect_recipient();
    fake_delivery->should_succeed = false;
    fake_delivery->unsent_uids_to_return = { kRecipientUid };

    const json request = build_chat_message_json(kRoomIdHex, kSenderUid, "hello");
    const auto start = std::chrono::steady_clock::now();
    const bool result = service->process_chat_message(request, kSenderSocket);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_TRUE(result);
    EXPECT_TRUE(fake_message_repo->last_insert_called);
    EXPECT_LT(elapsed, std::chrono::milliseconds(500));
    ASSERT_EQ(fake_delayed_runner->pending.size(), 1u);
    EXPECT_EQ(fake_delayed_runner->scheduled_delays[0], std::chrono::seconds(1));
    EXPECT_EQ(resend_count_to_recipient(), 0u); // まだ再送は実行されていない
}

// 再送が失敗し続ける場合、1秒→3秒→5秒の間隔でmax_resend_count回まで再送して諦めること
TEST_F(ChatUseCaseTest, ResendRetriesWithBackoffUntilMaxAttempts)
{
    connect_recipient();
    fake_delivery->should_succeed = false;
    fake_delivery->unsent_uids_to_return = { kRecipientUid };

    ASSERT_TRUE(service->process_chat_message(build_chat_message_json(kRoomIdHex, kSenderUid, "hello"), kSenderSocket));
    fake_delayed_runner->run_all();

    EXPECT_EQ(resend_count_to_recipient(), 3u);
    const std::vector<std::chrono::milliseconds> expected_delays = {
        std::chrono::seconds(1), std::chrono::seconds(3), std::chrono::seconds(5)
    };
    EXPECT_EQ(fake_delayed_runner->scheduled_delays, expected_delays);
    EXPECT_TRUE(fake_delayed_runner->pending.empty());
}

// 再送が成功したら、それ以上再送しないこと
TEST_F(ChatUseCaseTest, ResendStopsAfterSuccess)
{
    connect_recipient();
    fake_delivery->should_succeed = false;
    fake_delivery->unsent_uids_to_return = { kRecipientUid };

    ASSERT_TRUE(service->process_chat_message(build_chat_message_json(kRoomIdHex, kSenderUid, "hello"), kSenderSocket));

    fake_delivery->should_succeed = true; // 1回目の再送の時点で回線が復旧したケース
    fake_delayed_runner->run_all();

    EXPECT_EQ(resend_count_to_recipient(), 1u);
    EXPECT_TRUE(fake_delayed_runner->pending.empty());
}

// 受信者がオフラインになった場合は再送しないこと(DB保存済みのため次回SIGNINで受け取れる)
TEST_F(ChatUseCaseTest, ResendStopsWhenRecipientIsOffline)
{
    // connect_recipient()を呼ばない = 受信者は接続していない
    fake_delivery->should_succeed = false;
    fake_delivery->unsent_uids_to_return = { kRecipientUid };

    ASSERT_TRUE(service->process_chat_message(build_chat_message_json(kRoomIdHex, kSenderUid, "hello"), kSenderSocket));
    fake_delayed_runner->run_all();

    EXPECT_EQ(resend_count_to_recipient(), 0u);
    EXPECT_EQ(fake_delayed_runner->scheduled_delays.size(), 1u); // 1回目の予約のみで終わる
}

#include "cost_define.h"
#include "server.h"

namespace http
{
std::vector<std::unique_ptr<httpserver::PeerPoolSlot>> httpserver::peer_pool_slots;

std::shared_ptr<httppeer> httpserver::acquire_peer(unsigned int ioc_index)
{
    // run() 尚未填槽（测试代码/静态对象提前取 peer）：没有池可用，直接造裸对象。
    if (ioc_index >= peer_pool_slots.size())
    {
        return std::shared_ptr<httppeer>(new httppeer());
    }
    auto &slot = peer_pool_slots[ioc_index];
    {
        std::lock_guard<std::mutex> lock(slot->mu);
        if (!slot->pool.empty())
        {
            auto p = std::move(slot->pool.back());
            slot->pool.pop_back();
            // 池里取出的对象自带回收 deleter，直接传出去
            return p;
        }
    }
    return std::shared_ptr<httppeer>(new httppeer(), [ioc_index](httppeer *p)
                                     {
                                         // hold 先接管所有权，且声明在锁的外层：复位和销毁都可能析构协程帧、
                                         // 帧里再释放一个 peer，攥着同一把非递归 mutex 会死锁。
                                         std::shared_ptr<httppeer> hold(p);
                                         // ~httpserver 已 clear() 槽、外部引用此刻才放掉：
                                         // 空 vector 取下标是 UB，size()==0 还会除零，只销毁不回池。
                                         if (ioc_index >= peer_pool_slots.size())
                                         {
                                             return;
                                         }
                                         // 丢弃旗先读再复位：置真说明还有在途定时器/fastcgi 回调，
                                         // 这种对象绝不能进池被新请求继承，只销毁。
                                         bool discard = hold->no_repool;
                                         hold->reset_for_reuse();
                                         auto &target_slot = peer_pool_slots[ioc_index];
                                         if (!discard && !target_slot->closed.load())
                                         {
                                             std::lock_guard<std::mutex> lock(target_slot->mu);
                                             if (target_slot->pool.size() < PEER_POOL_MAX / peer_pool_slots.size())
                                             {
                                                 target_slot->pool.push_back(std::move(hold));
                                             }
                                         }
                                         // 走到这里 hold 还非空就是丢弃或池满（或 push_back 抛了），在锁外销毁。
                                     });
}
} // namespace http

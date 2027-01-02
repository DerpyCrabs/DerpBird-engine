#include <LibFetch/Loader/DerpBirdInsertionAuthority.h>
#include <AK/HashMap.h>
#include <AK/NeverDestroyed.h>
#include <AK/NumericLimits.h>
#include <thread>

namespace Web {

// One registry in LibFetch, shared by its embedding executables. It owns no
// authorities; each destructor removes its entry. Identities are never reused.
static auto& authorities()
{
    static NeverDestroyed<HashMap<u64, DerpBirdInsertionAuthority*>> entries;
    return *entries;
}

static void verify_authority_thread()
{
    static auto const authority_thread = std::this_thread::get_id();
    VERIFY(std::this_thread::get_id() == authority_thread);
}

DerpBirdInsertionAuthority::DerpBirdInsertionAuthority(Function<bool()> active)
    : m_active(move(active))
{
    verify_authority_thread();
    static u64 next_identity = 0;
    VERIFY(next_identity < NumericLimits<u64>::max() - 1);
    m_identity = ++next_identity;
    authorities().set(m_identity, this);
}

DerpBirdInsertionAuthority::DerpBirdInsertionAuthority(RevokedTag)
    : m_revoked(true)
    , m_identity(NumericLimits<u64>::max())
{
}

NonnullRefPtr<DerpBirdInsertionAuthority> DerpBirdInsertionAuthority::create(Function<bool()> active)
{
    return adopt_ref(*new DerpBirdInsertionAuthority(move(active)));
}

DerpBirdInsertionAuthority::~DerpBirdInsertionAuthority()
{
    if (m_identity != NumericLimits<u64>::max()) {
        verify_authority_thread();
        authorities().remove(m_identity);
    }
}

RefPtr<DerpBirdInsertionAuthority> DerpBirdInsertionAuthority::resolve(u64 identity)
{
    verify_authority_thread();
    if (!identity) return nullptr;
    if (auto entry = authorities().get(identity); entry.has_value())
        return RefPtr { *entry };
    // An expired nonzero identity is revoked, not an ordinary page request.
    // Retain no document and never turn it back into an unprivileged fallback.
    static NeverDestroyed<NonnullRefPtr<DerpBirdInsertionAuthority>> revoked { adopt_ref(*new DerpBirdInsertionAuthority(RevokedTag {})) };
    return *revoked;
}

}
